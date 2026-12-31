#include "ui/macos/macos_settings_window.h"
#include "ui/macos/macos_ui_common.h"
#include "ai/ai_client.h"
#include "ai/ai_decision.h"
#include "ai/local_runtime.h"
#include "audio/tts_cloud.h"
#include "audio/tts_voices.h"
#include "caption/caption_client.h"
#include "capture/macos/screen_capture_mac.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "common/version.h"
#include "dict/system_dict.h"
#include "input/touchpad_gesture.h"
#include "platform/platform.h"
#include "ui/settings_presets.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

@interface HoverDictFlippedView : NSView
@end

@implementation HoverDictFlippedView
- (BOOL)isFlipped { return YES; }
@end

@interface HoverDictRowClickView : NSView
@property (nonatomic, weak) id target;
@property (nonatomic, assign) SEL action;
@property (nonatomic, assign) NSInteger rowTag;
@end

@implementation HoverDictRowClickView
- (void)mouseDown:(NSEvent*)event {
    (void)event;
}
- (void)mouseUp:(NSEvent*)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    if (NSPointInRect(pt, self.bounds) && self.target && self.action) {
        [NSApp sendAction:self.action to:self.target from:self];
    }
}
@end

@interface HoverDictSettingsDelegate : NSObject <NSWindowDelegate, NSToolbarDelegate, NSTableViewDataSource, NSTableViewDelegate, NSTextFieldDelegate, NSSearchFieldDelegate>
@property (nonatomic, assign) hoverdict::MacSettingsWindow::Impl* owner;
- (void)onSwitchChanged:(id)sender;
- (void)onSelectProvider:(id)sender;
- (void)onVisionModelChanged:(id)sender;
- (void)onTransModelChanged:(id)sender;
- (void)onSpeechModelChanged:(id)sender;
- (void)onTtsModelChanged:(id)sender;
- (void)onOpenModelLibrary:(id)sender;
- (void)onCloseModelLibrary:(id)sender;
- (void)onTestConnection:(id)sender;
- (void)onAutoDetectExternal:(id)sender;
- (void)onExternalPreset:(id)sender;
- (void)onExtAsrModeChanged:(id)sender;
- (void)onExtTtsModeChanged:(id)sender;
- (void)onCloudModeChanged:(id)sender;
- (void)onGeminiTransModelChanged:(id)sender;
- (void)onCloudPreset:(id)sender;
- (void)onOpenModelsFolder:(id)sender;
- (void)onAddLocalGguf:(id)sender;
- (void)onLibSubtab:(id)sender;
- (void)onCatalogFilterChanged:(id)sender;
- (void)onHfMirrorChanged:(id)sender;
- (void)onDownloadOfficialModel:(id)sender;
- (void)onCancelModelDownload:(id)sender;
- (void)onDeleteInstalledModel:(id)sender;
- (void)onHfSearch:(id)sender;
- (void)onHfInspectHit:(id)sender;
- (void)onHfDownload:(id)sender;
- (void)onTrackpadGestureChanged:(id)sender;
- (void)onShortcutChanged:(id)sender;
- (void)onParaDragChanged:(id)sender;
- (void)onParaShortcutChanged:(id)sender;
- (void)onCaptionShortcutChanged:(id)sender;
- (void)onThemeChanged:(id)sender;
- (void)onCapTransFontChanged:(id)sender;
- (void)onCapTransBgChanged:(id)sender;
- (void)onUiLangChanged:(id)sender;
- (void)onTargetLangChanged:(id)sender;
- (void)onSourceLangToggle:(id)sender;
- (void)onAccentChanged:(id)sender;
- (void)onTtsProviderChanged:(id)sender;
- (void)onOpenVoicePopover:(id)sender;
- (void)onVoiceDemoLangChanged:(id)sender;
- (void)onVoicePreviewCurrent:(id)sender;
- (void)onVoicePopoverSelectRow:(id)sender;
- (void)onVoicePopoverPlayRow:(id)sender;
- (void)onTtsSpeedChanged:(id)sender;
- (void)onTtsPitchChanged:(id)sender;
- (void)onTtsStyleChanged:(id)sender;
- (void)onOpenSetupGuide:(id)sender;
- (void)onDictMatchModeChanged:(id)sender;
- (void)onAddDictFile:(id)sender;
- (void)onRemoveDictAtRow:(id)sender;
- (void)onMoveDictUpAtRow:(id)sender;
- (void)onMoveDictDownAtRow:(id)sender;
- (void)onOpenDictCatalog:(id)sender;
- (void)onCloseDictCatalog:(id)sender;
- (void)onDictCatalogSourceChanged:(id)sender;
- (void)onDictCatalogTargetChanged:(id)sender;
- (void)onSwapDictCatalogLangs:(id)sender;
- (void)onResetDictCatalogFilters:(id)sender;
- (void)onDownloadCatalogDict:(id)sender;
- (void)onCancelDictDownload:(id)sender;
- (void)onOpenSysDictPicker:(id)sender;
- (void)onCloseSysDictPicker:(id)sender;
- (void)onIncludeSysDictAtRow:(id)sender;
- (void)onRemoveSysDictAtRow:(id)sender;
- (void)onIncludeAllActiveSysDicts:(id)sender;
- (void)onCheckUpdates:(id)sender;
- (void)onDownloadUpdate:(id)sender;
- (void)onCancelUpdate:(id)sender;
- (void)onRestartApplyUpdate:(id)sender;
- (void)onOpenReleasesPage:(id)sender;
@end

namespace hoverdict {
namespace {

struct MacShortcutPreset {
    const char* label;
    std::vector<int> vks;
};

struct MacDragPreset {
    StrId titleId;
    std::vector<int> vks;
};

const std::vector<MacShortcutPreset>& macHoldPresets() {
    static const std::vector<MacShortcutPreset> kPresets = {
        { "Option",                { KeyCode::Alt } },
        { "Option + `",            { KeyCode::Alt, KeyCode::Grave } },
        { "F8",                    { KeyCode::F8 } },
        { "Option + Shift",        { KeyCode::Alt, KeyCode::Shift } },
        { "Cmd + Option",          { KeyCode::Super, KeyCode::Alt } },
        { "Ctrl + Option",         { KeyCode::Control, KeyCode::Alt } },
        { "Ctrl + Shift",          { KeyCode::Control, KeyCode::Shift } },
        { "Ctrl + Shift + Option", { KeyCode::Control, KeyCode::Shift, KeyCode::Alt } },
        { "Ctrl",                  { KeyCode::Control } },
        { "Shift",                 { KeyCode::Shift } },
        { "Mouse4",                { KeyCode::XButton1 } },
        { "Mouse5",                { KeyCode::XButton2 } }
    };
    return kPresets;
}

const std::vector<MacDragPreset>& macDragPresets() {
    static const std::vector<MacDragPreset> kPresets = {
        { StrId::SetParaDragOptLeft,      { KeyCode::Alt, KeyCode::LButton } },
        { StrId::SetParaDragOptShiftLeft, { KeyCode::Alt, KeyCode::Shift, KeyCode::LButton } },
        { StrId::SetParaDragOptRight,     { KeyCode::Alt, KeyCode::RButton } },
        { StrId::SetParaDragMouse5,       { KeyCode::XButton2 } },
        { StrId::SetParaDragMouse4,       { KeyCode::XButton1 } },
        { StrId::SetParaDragMiddle,       { KeyCode::MButton } },
        { StrId::SetParaTriggerOff,       {} }
    };
    return kPresets;
}

const std::vector<MacShortcutPreset>& macSnipPresets() {
    static const std::vector<MacShortcutPreset> kPresets = {
        { "Option + Shift + Q",  { KeyCode::Alt, KeyCode::Shift, 'Q' } },
        { "Ctrl + Shift + Q",    { KeyCode::Control, KeyCode::Shift, 'Q' } },
        { "Option + Shift + S",  { KeyCode::Alt, KeyCode::Shift, 'S' } },
        { "Option + Shift + T",  { KeyCode::Alt, KeyCode::Shift, 'T' } },
        { "Ctrl + Shift + X",    { KeyCode::Control, KeyCode::Shift, 'X' } },
        { "Option + Q",          { KeyCode::Alt, 'Q' } },
        { "F8",                  { KeyCode::F8 } },
        { "F9",                  { KeyCode::F9 } },
        { "",                    {} }
    };
    return kPresets;
}

const std::vector<MacShortcutPreset>& macCaptionPresets() {
    static const std::vector<MacShortcutPreset> kPresets = {
        { "Ctrl + Shift + F7",   { KeyCode::Control, KeyCode::Shift, KeyCode::F7 } },
        { "Ctrl + Shift + F8",   { KeyCode::Control, KeyCode::Shift, KeyCode::F8 } },
        { "Ctrl + Shift + F9",   { KeyCode::Control, KeyCode::Shift, KeyCode::F9 } },
        { "Option + Shift + F7", { KeyCode::Alt, KeyCode::Shift, KeyCode::F7 } },
        { "",                    {} }
    };
    return kPresets;
}

std::string basenameFromPath(const std::string& p) {
    size_t pos = p.find_last_of("/\\");
    return (pos == std::string::npos) ? p : p.substr(pos + 1);
}

std::string upperAsciiCode(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return s;
}

std::string formatBytesPerSecUtf8(double bps) {
    if (!(bps > 1024.0)) return {};
    char buf[32];
    if (bps >= 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.1f MB/s", bps / (1024.0 * 1024.0));
    } else {
        std::snprintf(buf, sizeof(buf), "%.0f KB/s", bps / 1024.0);
    }
    return buf;
}

std::string localizeDictStageUtf8(UiLang lang, const std::string& rawStage) {
    std::string low = toLowerAscii(rawStage);
    if (low.find("extract") != std::string::npos) return trUtf8(lang, StrId::DictStageExtracting);
    if (low.find("index") != std::string::npos || low.find("build") != std::string::npos ||
        low.find("pack") != std::string::npos) return trUtf8(lang, StrId::DictStageIndexing);
    if (low.find("download") != std::string::npos || low.empty()) return trUtf8(lang, StrId::DictStageDownloading);
    return rawStage;
}

bool isHfChinaMirror(const std::string& url) {
    return toLowerAscii(url).find("hf-mirror.com") != std::string::npos;
}

bool sameInstalledModelList(const std::vector<InstalledModel>& a,
                            const std::vector<InstalledModel>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id ||
            a[i].displayName != b[i].displayName ||
            a[i].role != b[i].role ||
            a[i].totalBytes != b[i].totalBytes ||
            a[i].modelPath != b[i].modelPath ||
            a[i].mmprojPath != b[i].mmprojPath) {
            return false;
        }
    }
    return true;
}

} // namespace

struct MacSettingsWindow::Impl {
    // Main Settings Window (macOS instant-apply System Settings layout — no Save/Cancel footer!)
    NSWindow* window = nil;
    NSSplitViewController* splitVC = nil;
    NSViewController* sidebarVC = nil;
    NSViewController* detailVC = nil;
    NSTableView* sidebarTable = nil;
    HoverDictSettingsDelegate* delegate = nil;
    NSScrollView* contentScroll = nil;
    bool suppressingSidebarSelection = false;

    // Model Library Popup Window (opened from AI Setup -> Built-in Local)
    NSWindow* modelLibWindow = nil;
    NSScrollView* modelLibScroll = nil;
    NSTextField* modelLibTitleLbl = nil;
    NSTextField* modelLibStorageLbl = nil;
    NSButton* modelLibAddBtn = nil;
    NSButton* modelLibFolderBtn = nil;
    NSSegmentedControl* modelLibSubSeg = nil;
    NSTextField* modelLibMirrorLbl = nil;
    NSSegmentedControl* modelLibMirrorSeg = nil;
    NSTextField* modelLibStatusLbl = nil;
    NSButton* modelLibDoneBtn = nil;

    // Active controls bound for live readback
    // Tab 0: General
    NSTextField* holdMsTf = nil;
    NSSwitch* autoDismissSw = nil;
    NSSwitch* highlightWordSw = nil;
    NSSwitch* paraEnabledSw = nil;
    NSSwitch* historyEnabledSw = nil;
    NSSwitch* launchStartupSw = nil;
    NSSwitch* startMinimizedSw = nil;
    NSStackView* permRowView = nil;
    NSView* permBadgeView = nil;
    NSTextField* permSummaryLbl = nil;

    // Tab 1: Languages
    NSSwitch* autoReadSw = nil;

    // Voice Selector Popover & Inline Preview Controls (shared across Languages & AI Setup tabs)
    NSPopover* voicePopover = nil;
    NSScrollView* voicePopoverScroll = nil;
    NSLayoutConstraint* voicePopoverDocWidthConstraint = nil;
    NSPopUpButton* voicePopoverDemoPop = nil;
    NSTextField* voicePopoverErrorLbl = nil;
    NSMutableArray<NSButton*>* voicePopoverPlayBtns = nil;
    NSButton* voiceInlineTryBtn = nil;
    NSPopover* voiceErrorPopover = nil;

    // Tab 2: AI Setup
    NSPopUpButton* visionModelPop = nil;
    NSPopUpButton* transModelPop = nil;
    NSPopUpButton* speechModelPop = nil;
    NSPopUpButton* ttsModelPop = nil;
    NSPopUpButton* geminiTransModelPop = nil;
    NSTextField* ttsCloudModelTf = nil;
    NSTextField* ttsCloudVoiceTf = nil;
    NSTextField* hwSummaryLbl = nil;
    NSStackView* aiTestStatusRow = nil;
    NSImageView* aiTestStatusIcon = nil;
    NSTextField* aiTestStatusLbl = nil;
    NSLayoutConstraint* aiTestStatusLeading = nil;
    NSLayoutConstraint* aiTestStatusTrailing = nil;

    NSTextField* extEndpointTf = nil;
    NSTextField* extModelTf = nil;
    NSTextField* extTransEpTf = nil;
    NSTextField* extTransModelTf = nil;
    NSSecureTextField* extKeyTf = nil;
    NSSwitch* extVisionSw = nil;
    NSTextField* extAsrEndpointTf = nil;
    NSTextField* extAsrModelTf = nil;
    NSTextField* extTtsEndpointTf = nil;
    NSTextField* extTtsModelTf = nil;
    NSTextField* extTtsVoiceTf = nil;

    NSTextField* cloudEndpointTf = nil;
    NSTextField* cloudModelTf = nil;
    NSSecureTextField* cloudKeyTf = nil;
    NSSwitch* cloudVisionSw = nil;
    NSSwitch* cloudFastSw = nil;
    NSTextField* cloudTransModelTf = nil;
    NSTextField* cloudDecisionModelTf = nil;

    // Tab 3: Dictionaries
    NSTextField* dictDlStatusLbl = nil;
    NSProgressIndicator* dictTabProgressBar = nil;

    // Dictionary Catalog Popup Window (Source -> Target filter + search + live 320+ FreeDict catalog)
    NSWindow* dictCatalogWindow = nil;
    NSScrollView* dictCatalogScroll = nil;
    NSLayoutConstraint* dictCatalogDocWidthConstraint = nil;
    NSTextField* dictCatalogTitleLbl = nil;
    NSTextField* dictCatalogSubLbl = nil;
    NSTextField* dictCatalogCountLbl = nil;
    NSTextField* dictSourceLbl = nil;
    NSPopUpButton* dictSourcePop = nil;
    NSButton* dictSwapBtn = nil;
    NSTextField* dictTargetLbl = nil;
    NSPopUpButton* dictTargetPop = nil;
    NSSearchField* dictSearchField = nil;
    NSButton* dictShowAllBtn = nil;
    NSButton* dictImportLocalBtn = nil;
    NSTextField* dictCatalogStatusLbl = nil;
    NSButton* dictCatalogDoneBtn = nil;
    NSTextField* dictActiveRowStageLbl = nil;
    NSProgressIndicator* dictActiveRowBar = nil;

    // Include macOS Dictionaries Picker Window
    NSWindow* sysDictWindow = nil;
    NSScrollView* sysDictScroll = nil;
    NSLayoutConstraint* sysDictDocWidthConstraint = nil;
    NSTextField* sysDictTitleLbl = nil;
    NSTextField* sysDictSubLbl = nil;
    NSSearchField* sysDictSearchField = nil;
    NSButton* sysDictIncludeAllBtn = nil;
    NSButton* sysDictDoneBtn = nil;

    // Tab 4: About & Updates
    NSSwitch* autoCheckUpdatesSw = nil;
    NSTextField* aboutStatusLbl = nil;
    NSProgressIndicator* aboutProgressBar = nil;

    // Model Library Popup dynamic controls
    NSTextField* hfQueryTf = nil;
    NSTextField* hfStatusLbl = nil;
    NSPopUpButton* hfQuantPop = nil;
    NSTextField* dlProgressLbl = nil;

    AppConfig draft{};
    AppConfig lastApplied{};
    ModelManager* modelMgr = nullptr;
    DictDownloader* dictDl = nullptr;
    UpdateManager* updateMgr = nullptr;
    UpdateSnapshot updateSnap;
    ApplyCallback onApply;
    BeforeDeleteModelCallback onBeforeDelete;
    OpenOnboardingCallback onOpenOnboarding;
    ApplyUpdateRestartCallback onApplyUpdateAndRestart;
    PreviewTtsCallback onPreviewTts;
    CancelPreviewTtsCallback onCancelPreviewTts;
    std::function<void()> onClosed;
    bool open = false;

    std::vector<SystemTtsVoiceInfo> cachedOsVoices;
    bool osVoicesLoaded = false;
    bool osVoicesScanning = false;
    std::vector<TtsVoiceOption> geminiDiscoveredVoices;
    std::string geminiVoicesCacheKey;
    std::vector<TtsVoiceOption> voicePopoverOptions;
    std::vector<TtsDemoSample> voicePopoverDemos;
    std::string activeDemoLangCode;
    uint64_t activePreviewGen = 0;
    bool previewPlaying = false;
    bool previewLoading = false;
    std::string previewVoiceId;
    std::string previewErrorText;

    int activeTab = 0;       // 0=General, 1=Languages, 2=AI Setup, 3=Offline Dictionaries, 4=About
    int libSubtab = 0;       // 0=Installed, 1=Official Catalog, 2=Hugging Face
    int catalogFilter = 0;   // 0=All, 1=Vision, 2=Translators, 3=Speech, 4=Voice (TTS)
    UiLang lastSidebarLang = UiLang::En;
    bool sidebarLangInitialized = false;
    bool hasShownOnce = false;
    HoverDictFlippedView* tabDocs[5] = { nil, nil, nil, nil, nil };
    bool tabDirty[5] = { true, true, true, true, true };
    NSLayoutConstraint* activeDocWidthConstraint = nil;
    NSLayoutConstraint* modelLibDocWidthConstraint = nil;

    // Async-populated system, model, & dictionary caches (zero synchronous disk/IPC stalls on UI thread)
    platform::TouchpadCapabilities cachedTpCaps{ true, true, true };
    bool tpCapsKnown = false;
    bool cachedHasScreenPerm = true;
    bool cachedHasAxPerm = true;
    bool permsKnown = false;
    std::vector<SystemDictInfo> cachedInstalledSysDicts;
    std::vector<SystemDictInfo> filteredSysDicts;
    std::unordered_map<std::string, std::string> cachedCatalogDictPaths;
    std::unordered_map<std::string, uint64_t> cachedLocalDictSizes;
    std::vector<OfficialDictSpec> dictFullCatalog;
    std::vector<OfficialDictSpec> dictFilteredCatalog;
    std::vector<std::string> dictSourceLangCodes;
    std::vector<std::string> dictTargetLangCodes;
    std::string dictSourceFilter;
    std::string dictTargetFilter;
    std::string dictSearchQuery;
    std::string dictCatalogNotice;
    bool dictCatalogFiltersInitialized = false;
    bool dictCatalogLoading = false;
    bool dictLiveCatalogLoaded = false;
    uint64_t dictObsToken = 0;
    uint64_t dictLiveFetchGen = 0;
    std::string sysDictSearchQuery;
    uint64_t modelScanGen = 0;
    uint64_t dictProbeGen = 0;
    uint64_t sysCapsGen = 0;

    std::vector<InstalledModel> installedModels;
    std::vector<InstalledModel> visionModels;
    std::vector<InstalledModel> transModels;
    std::vector<InstalledModel> speechModels;
    std::vector<InstalledModel> ttsModels;
    HardwareAccelInventory hwInv;
    std::string hfQueryDraft;
    std::string hfLastStatus;
    std::vector<MarketSearchHit> hfHits;
    MarketRepoInspect hfInspect;
    uint64_t aiTestGen = 0;
    std::shared_ptr<std::atomic<bool>> aliveToken = std::make_shared<std::atomic<bool>>(true);

    ~Impl() {
        aliveToken->store(false, std::memory_order_release);
        ++aiTestGen;
        if (dictDl && dictObsToken != 0) {
            dictDl->removeProgressObserver(dictObsToken);
            dictObsToken = 0;
        }
        if (updateMgr) updateMgr->setObserver(nullptr);
        if (sidebarTable) {
            sidebarTable.delegate = nil;
            sidebarTable.dataSource = nil;
        }
        if (dictSearchField) dictSearchField.delegate = nil;
        if (sysDictSearchField) sysDictSearchField.delegate = nil;
        if (voicePopover) {
            [voicePopover close];
            voicePopover = nil;
        }
        if (voiceErrorPopover) {
            [voiceErrorPopover close];
            voiceErrorPopover = nil;
        }
        if (onCancelPreviewTts) onCancelPreviewTts();
        if (sysDictWindow) {
            sysDictWindow.delegate = nil;
            [sysDictWindow orderOut:nil];
        }
        if (dictCatalogWindow) {
            dictCatalogWindow.delegate = nil;
            [dictCatalogWindow orderOut:nil];
        }
        if (modelLibWindow) {
            modelLibWindow.delegate = nil;
            [modelLibWindow orderOut:nil];
        }
        if (window) {
            window.delegate = nil;
            [window orderOut:nil];
        }
        if (delegate) {
            delegate.owner = nullptr;
            delegate = nil;
        }
    }

    UiLang currentLang() const {
        return resolveUiLanguage(draft.uiLanguage);
    }

    bool applyDraftIfChanged(bool force = false) {
        const AiProvider prov = draft.ai.effectiveProvider();
        if (prov == AiProvider::BuiltinLocal) {
            applyIdealManagedLlamaDefaults(draft.ai.managedLlama);
        } else if (prov == AiProvider::ExternalLocal) {
            draft.ai.mode = draft.ai.effectiveIsSplit() ? "local_split" : "local_vlm";
        }
        if (!force && draft == lastApplied) return false;
        lastApplied = draft;
        if (onApply) onApply(draft);
        return true;
    }

    void syncUseSystemDictionaryFlag() {
        draft.useSystemDictionary = std::any_of(
            draft.dictionaries.begin(), draft.dictionaries.end(),
            [](const std::string& p) { return isMacSystemDictToken(p); });
    }

    // Returns the effective ordered dictionary priority list matching DictManager::loadFromPaths().
    std::vector<std::string> effectiveDictPriorityList() const {
        std::vector<std::string> list;
        for (const auto& d : draft.dictionaries) {
            if (!d.empty() && std::find(list.begin(), list.end(), d) == list.end()) {
                list.push_back(d);
            }
        }
        return list;
    }

    const SystemDictInfo* findInstalledSysDictByToken(const std::string& tok) const {
        const std::string id = extractMacSystemDictId(tok);
        for (const auto& info : cachedInstalledSysDicts) {
            if (info.token == tok || (!id.empty() && info.id == id)) return &info;
        }
        return nullptr;
    }

    bool isCatalogSpecInstalled(const OfficialDictSpec& sp) const {
        auto it = cachedCatalogDictPaths.find(sp.id);
        if (it != cachedCatalogDictPaths.end() && !it->second.empty()) return true;
        std::string hintLow = toLowerAscii(sp.installedHintRelPath);
        if (!hintLow.empty()) {
            for (const auto& d : draft.dictionaries) {
                std::string dn = toLowerAscii(d);
                std::replace(dn.begin(), dn.end(), '\\', '/');
                if (dn.find(hintLow) != std::string::npos) return true;
            }
        }
        return false;
    }

    void clearTabControlRefs(int tab) {
        if (tab == 0) {
            holdMsTf = nil;
            autoDismissSw = highlightWordSw = paraEnabledSw = historyEnabledSw = nil;
            launchStartupSw = startMinimizedSw = nil;
            permRowView = nil;
            permBadgeView = nil;
            permSummaryLbl = nil;
        } else if (tab == 1) {
            autoReadSw = nil;
            voiceInlineTryBtn = nil;
        } else if (tab == 2) {
            ttsCloudModelTf = ttsCloudVoiceTf = nil;
            voiceInlineTryBtn = nil;
            visionModelPop = transModelPop = speechModelPop = ttsModelPop = geminiTransModelPop = nil;
            hwSummaryLbl = aiTestStatusLbl = nil;
            aiTestStatusRow = nil;
            aiTestStatusIcon = nil;
            aiTestStatusLeading = aiTestStatusTrailing = nil;
            extEndpointTf = extModelTf = extTransEpTf = extTransModelTf = nil;
            extAsrEndpointTf = extAsrModelTf = extTtsEndpointTf = extTtsModelTf = extTtsVoiceTf = nil;
            extKeyTf = nil;
            extVisionSw = nil;
            cloudEndpointTf = cloudModelTf = cloudTransModelTf = cloudDecisionModelTf = nil;
            cloudKeyTf = nil;
            cloudVisionSw = cloudFastSw = nil;
        } else if (tab == 3) {
            dictDlStatusLbl = nil;
            dictTabProgressBar = nil;
        } else if (tab == 4) {
            autoCheckUpdatesSw = nil;
            aboutStatusLbl = nil;
            aboutProgressBar = nil;
        }
    }

    void invalidateTab(int tab) {
        if (tab < 0 || tab >= 5) return;
        tabDirty[tab] = true;
        tabDocs[tab] = nil;
        clearTabControlRefs(tab);
    }

    void invalidateAllTabs() {
        for (int i = 0; i < 5; ++i) invalidateTab(i);
    }

    void clearModelLibContentRefs() {
        hfQueryTf = hfStatusLbl = dlProgressLbl = nil;
        hfQuantPop = nil;
    }

    bool applyScannedModels(std::vector<InstalledModel> scanned) {
        const bool changed = !sameInstalledModelList(installedModels, scanned);
        installedModels = std::move(scanned);
        visionModels.clear();
        transModels.clear();
        speechModels.clear();
        ttsModels.clear();
        for (const auto& m : installedModels) {
            if (m.role == ModelRole::SpeechRecognition) {
                speechModels.push_back(m);
                continue;
            }
            if (m.role == ModelRole::TextToSpeech) {
                ttsModels.push_back(m);
                continue;
            }
            if (m.role == ModelRole::VisionAndTranslate || m.hasVision()) visionModels.push_back(m);
            transModels.push_back(m);
        }
        return changed;
    }

    bool autoBindFromCachedModels(const std::string& preferModelId, bool applyImmediately) {
        if (draft.ai.effectiveProvider() != AiProvider::BuiltinLocal) return false;
        if (!draft.ai.managedLlama.modelPath.empty() &&
            fileExistsUtf8(resolvePathUtf8(draft.ai.managedLlama.modelPath))) {
            return false;
        }
        const InstalledModel* chosen = nullptr;
        if (!preferModelId.empty()) {
            for (const auto& m : visionModels) {
                if (m.id == preferModelId) { chosen = &m; break; }
            }
        }
        if (!chosen && !visionModels.empty()) chosen = &visionModels[0];
        if (!chosen && !transModels.empty()) chosen = &transModels[0];
        if (!chosen) return false;
        ModelManager::applyLocalModelSelection(draft, chosen, nullptr);
        if (applyImmediately) {
            applyDraftIfChanged(false);
        }
        return true;
    }

    void refreshInstalledModelsAsync(std::string preferBindModelId = {},
                                     bool applyBindImmediately = false,
                                     bool forceUiRefresh = false) {
        ModelManager* mgr = modelMgr;
        if (!mgr) return;
        const uint64_t gen = ++modelScanGen;
        auto token = aliveToken;
        Impl* self = this;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            std::vector<InstalledModel> scanned = mgr->scanInstalledModels();
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire) || self->modelScanGen != gen) return;
                const bool changed = self->applyScannedModels(std::move(scanned));
                const bool bound = (!preferBindModelId.empty() || applyBindImmediately)
                    ? self->autoBindFromCachedModels(preferBindModelId, applyBindImmediately)
                    : false;
                if (changed || bound || forceUiRefresh) {
                    self->tabDirty[1] = true;
                    self->tabDirty[2] = true;
                    if (self->open && (self->activeTab == 1 || self->activeTab == 2)) {
                        self->presentActiveTab(false, false);
                    }
                    if (self->modelLibWindow && self->modelLibWindow.isVisible) {
                        self->rebuildModelLibraryContent();
                    }
                }
            });
        });
    }

    void refreshDictDiscoveryAsync() {
        DictDownloader* dl = dictDl;
        std::vector<OfficialDictSpec> catSnap = dictFullCatalog.empty() ? getOfficialDictCatalog() : dictFullCatalog;
        std::vector<std::string> curDicts = draft.dictionaries;
        const uint64_t gen = ++dictProbeGen;
        auto token = aliveToken;
        Impl* self = this;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            std::vector<SystemDictInfo> sysDicts = listInstalledSystemDictionaries();
            std::unordered_map<std::string, std::string> foundPaths;
            if (dl) {
                foundPaths.reserve(catSnap.size());
                for (const auto& sp : catSnap) {
                    std::string p = dl->findInstalledPath(sp);
                    if (!p.empty()) foundPaths.emplace(sp.id, std::move(p));
                }
            }
            std::unordered_map<std::string, uint64_t> localSizes;
            for (const auto& d : curDicts) {
                if (isMacSystemDictToken(d)) continue;
                uint64_t sz = getFileSize64Utf8(resolvePathUtf8(d));
                if (sz > 0) localSizes.emplace(d, sz);
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire) || self->dictProbeGen != gen) return;
                bool sysChanged = (self->cachedInstalledSysDicts.size() != sysDicts.size());
                if (!sysChanged) {
                    for (size_t i = 0; i < sysDicts.size(); ++i) {
                        if (self->cachedInstalledSysDicts[i].id != sysDicts[i].id ||
                            self->cachedInstalledSysDicts[i].activeInOs != sysDicts[i].activeInOs) {
                            sysChanged = true;
                            break;
                        }
                    }
                }
                if (sysChanged || self->cachedCatalogDictPaths != foundPaths || self->cachedLocalDictSizes != localSizes) {
                    self->cachedInstalledSysDicts = std::move(sysDicts);
                    self->cachedCatalogDictPaths = std::move(foundPaths);
                    self->cachedLocalDictSizes = std::move(localSizes);
                    self->tabDirty[3] = true;
                    if (self->open && self->activeTab == 3) {
                        self->presentActiveTab(false, false);
                    }
                    if (self->dictCatalogWindow && self->dictCatalogWindow.isVisible) {
                        self->rebuildDictCatalogListOnly();
                    }
                    if (self->sysDictWindow && self->sysDictWindow.isVisible) {
                        self->rebuildSysDictPickerContent();
                    }
                }
            });
        });
    }

    void updatePermSummaryInPlace() {
        if (!permSummaryLbl) return;
        UiLang lang = currentLang();
        const bool ok = cachedHasScreenPerm && cachedHasAxPerm;
        std::string permStr = trFmtUtf8(
            lang, StrId::SetMacPermSummaryFmt,
            trUtf8(lang, cachedHasScreenPerm ? StrId::MacPermGranted : StrId::MacPermMissing),
            trUtf8(lang, cachedHasAxPerm ? StrId::MacPermGranted : StrId::MacPermMissing));
        permSummaryLbl.stringValue = macui::nsFromUtf8(permStr);
        permSummaryLbl.textColor = ok ? [NSColor systemGreenColor] : [NSColor systemOrangeColor];
        if (permRowView && permBadgeView) {
            NSView* freshBadge = macui::makeSymbolBadge(
                ok ? @"checkmark.shield.fill" : @"exclamationmark.shield.fill",
                ok ? [NSColor systemGreenColor] : [NSColor systemOrangeColor], 26.0);
            [permRowView removeArrangedSubview:permBadgeView];
            [permBadgeView removeFromSuperview];
            [permRowView insertArrangedSubview:freshBadge atIndex:0];
            permBadgeView = freshBadge;
        }
    }

    void refreshSystemCapabilitiesAsync() {
        const uint64_t gen = ++sysCapsGen;
        auto token = aliveToken;
        Impl* self = this;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            const auto tp = platform::detectTouchpadCapabilities();
            const bool hasSc = MacScreenCapture::hasScreenCapturePermission();
            const bool hasAx = (AXIsProcessTrusted() == true);
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire) || self->sysCapsGen != gen) return;
                const bool tpDiff = !self->tpCapsKnown ||
                                    (self->cachedTpCaps.hasTouchpad != tp.hasTouchpad) ||
                                    (self->cachedTpCaps.supportsForceClick != tp.supportsForceClick);
                const bool permDiff = !self->permsKnown ||
                                      (self->cachedHasScreenPerm != hasSc) ||
                                      (self->cachedHasAxPerm != hasAx);
                self->cachedTpCaps = tp;
                self->tpCapsKnown = true;
                self->cachedHasScreenPerm = hasSc;
                self->cachedHasAxPerm = hasAx;
                self->permsKnown = true;
                if (tpDiff) {
                    self->tabDirty[0] = true;
                    if (self->open && self->activeTab == 0) {
                        self->presentActiveTab(false, false);
                    }
                } else if (permDiff) {
                    self->updatePermSummaryInPlace();
                }
            });
        });
    }

    void captureCurrentTabInputs() {
        if (activeTab == 0) {
            if (holdMsTf) {
                int raw = std::atoi(macui::utf8FromNs(holdMsTf.stringValue).c_str());
                int clamped = std::clamp(raw > 0 ? raw : draft.holdMs, 50, 2000);
                draft.holdMs = clamped;
                NSString* expected = macui::nsFromUtf8(std::to_string(clamped));
                if (![holdMsTf.stringValue isEqualToString:expected]) {
                    holdMsTf.stringValue = expected;
                }
            }
            if (autoDismissSw) draft.autoDismissOnLeave = (autoDismissSw.state == NSControlStateValueOn);
            if (highlightWordSw) draft.highlightPickedWord = (highlightWordSw.state == NSControlStateValueOn);
            if (paraEnabledSw) draft.paragraphTranslateEnabled = (paraEnabledSw.state == NSControlStateValueOn);
            if (historyEnabledSw) draft.historyEnabled = (historyEnabledSw.state == NSControlStateValueOn);
            if (launchStartupSw) draft.launchAtStartup = (launchStartupSw.state == NSControlStateValueOn);
            if (startMinimizedSw) draft.startMinimized = (startMinimizedSw.state == NSControlStateValueOn);
        } else if (activeTab == 1) {
            if (autoReadSw) draft.autoReadOnHover = (autoReadSw.state == NSControlStateValueOn);
        } else if (activeTab == 2) {
            if (draft.ai.effectiveProvider() == AiProvider::BuiltinLocal && visionModelPop && visionModelPop.enabled) {
                NSInteger idx = visionModelPop.indexOfSelectedItem;
                if (idx >= 0 && static_cast<size_t>(idx) < visionModels.size()) {
                    const InstalledModel* v = &visionModels[static_cast<size_t>(idx)];
                    const InstalledModel* tr = nullptr;
                    if (transModelPop) {
                        NSInteger tIdx = transModelPop.indexOfSelectedItem;
                        if (tIdx > 0 && static_cast<size_t>(tIdx - 1) < transModels.size()) {
                            tr = &transModels[static_cast<size_t>(tIdx - 1)];
                        }
                    }
                    ModelManager::applyLocalModelSelection(draft, v, tr);
                }
            }
            if (extEndpointTf) draft.ai.externalEndpoint = trimAscii(macui::utf8FromNs(extEndpointTf.stringValue));
            if (extModelTf) draft.ai.externalModel = trimAscii(macui::utf8FromNs(extModelTf.stringValue));
            if (extTransEpTf) draft.ai.externalTranslateEndpoint = trimAscii(macui::utf8FromNs(extTransEpTf.stringValue));
            if (extTransModelTf) draft.ai.externalTranslateModel = trimAscii(macui::utf8FromNs(extTransModelTf.stringValue));
            if (extKeyTf) draft.ai.externalApiKey = trimAscii(macui::utf8FromNs(extKeyTf.stringValue));
            if (extVisionSw) draft.ai.externalVisionEnabled = (extVisionSw.state == NSControlStateValueOn);
            if (extAsrEndpointTf) draft.ai.externalAsrEndpoint = trimAscii(macui::utf8FromNs(extAsrEndpointTf.stringValue));
            if (extAsrModelTf) draft.ai.externalAsrModel = trimAscii(macui::utf8FromNs(extAsrModelTf.stringValue));
            if (extTtsEndpointTf) draft.ai.externalTtsEndpoint = trimAscii(macui::utf8FromNs(extTtsEndpointTf.stringValue));
            if (extTtsModelTf) draft.ai.externalTtsModel = trimAscii(macui::utf8FromNs(extTtsModelTf.stringValue));
            if (extTtsVoiceTf) draft.ai.externalTtsVoice = trimAscii(macui::utf8FromNs(extTtsVoiceTf.stringValue));
            if (draft.ai.effectiveProvider() == AiProvider::ExternalLocal) {
                draft.ai.mode = draft.ai.effectiveIsSplit() ? "local_split" : "local_vlm";
            }

            if (draft.ai.effectiveProvider() == AiProvider::CloudApi) {
                if (cloudKeyTf) draft.ai.cloudApiKey = trimAscii(macui::utf8FromNs(cloudKeyTf.stringValue));
                if (cloudVisionSw) draft.ai.cloudVisionEnabled = (cloudVisionSw.state == NSControlStateValueOn);
                const CloudApiMode cm = inferCloudApiMode(draft.ai);
                if (cm != CloudApiMode::Custom) {
                    if (!draft.ai.cloudApiMode.empty() || !draft.ai.cloudApiKey.empty()) {
                        applyOfficialCloudApiMode(draft.ai, cm);
                    }
                    if (!officialCloudModeHasTranslateOptions(cm)) {
                        draft.captionUseLiveTranslate = false;
                    }
                } else {
                    if (ttsCloudModelTf) draft.ttsCloudModel = trimAscii(macui::utf8FromNs(ttsCloudModelTf.stringValue));
                    if (ttsCloudVoiceTf) draft.ttsCloudVoice = trimAscii(macui::utf8FromNs(ttsCloudVoiceTf.stringValue));
                    if (cloudEndpointTf) draft.ai.cloudEndpoint = trimAscii(macui::utf8FromNs(cloudEndpointTf.stringValue));
                    if (cloudModelTf) draft.ai.cloudModel = trimAscii(macui::utf8FromNs(cloudModelTf.stringValue));
                    if (cloudFastSw) draft.ai.cloudFastPipeline = (cloudFastSw.state == NSControlStateValueOn);
                    if (cloudTransModelTf) draft.ai.cloudTranslateModel = trimAscii(macui::utf8FromNs(cloudTransModelTf.stringValue));
                    if (cloudDecisionModelTf) draft.ai.cloudDecisionModel = trimAscii(macui::utf8FromNs(cloudDecisionModelTf.stringValue));
                    if (cloudEndpointTf || cloudModelTf) {
                        draft.ai.cloudApiMode = "custom";
                    }
                    draft.captionUseLiveTranslate = false;
                }
                stashCloudProfile(draft, cm);
            }
        } else if (activeTab == 4) {
            if (autoCheckUpdatesSw) draft.autoCheckUpdates = (autoCheckUpdatesSw.state == NSControlStateValueOn);
        }
    }

    void refreshChromeLocalization(bool forceSidebarReload = false) {
        UiLang lang = currentLang();
        if (window) window.title = macui::nsFromUtf8(trUtf8(lang, StrId::SetWindowTitle));
        // Only reload the native source-list table when UI language actually changes (zero layout jitter).
        if (sidebarTable && (!sidebarLangInitialized || lastSidebarLang != lang || forceSidebarReload)) {
            lastSidebarLang = lang;
            sidebarLangInitialized = true;
            suppressingSidebarSelection = true;
            [sidebarTable reloadData];
            [sidebarTable selectRowIndexes:[NSIndexSet indexSetWithIndex:static_cast<NSUInteger>(activeTab)]
                      byExtendingSelection:NO];
            suppressingSidebarSelection = false;
        }
        if (modelLibWindow && modelLibWindow.isVisible) {
            rebuildModelLibraryContent();
        }
        if (dictCatalogWindow && dictCatalogWindow.isVisible) {
            rebuildDictCatalogChromeAndList();
        }
        if (sysDictWindow && sysDictWindow.isVisible) {
            rebuildSysDictPickerContent();
        }
    }

    void startHardwareProbe() {
        std::string exe = platform::defaultLlamaServerRelPath();
        if (LocalRuntimeManager::tryGetCachedHardwareAccel(exe, hwInv)) return;
        auto token = aliveToken;
        Impl* self = this;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            HardwareAccelInventory inv = LocalRuntimeManager::probeHardwareAccel(exe);
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire)) return;
                self->hwInv = inv;
                if (self->hwSummaryLbl) {
                    UiLang lang = resolveUiLanguage(self->draft.uiLanguage);
                    self->hwSummaryLbl.stringValue = macui::nsFromUtf8(
                        wideToUtf8(settings_ui::formatAutoHwSummaryLocalized(lang, self->hwInv)));
                }
            });
        });
    }

    void ensureWindow() {
        if (window) return;
        delegate = [[HoverDictSettingsDelegate alloc] init];
        delegate.owner = this;

        // 1) Standard AppKit Sidebar ViewController (macOS native source-list sidebar)
        sidebarVC = [[NSViewController alloc] init];
        NSView* sideRoot = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 210, 620)];
        sidebarVC.view = sideRoot;

        NSScrollView* sideScroll = [[NSScrollView alloc] init];
        sideScroll.drawsBackground = NO;
        sideScroll.hasVerticalScroller = NO;
        sideScroll.autohidesScrollers = YES;
        sideScroll.borderType = NSNoBorder;
        sideScroll.translatesAutoresizingMaskIntoConstraints = NO;

        sidebarTable = [[NSTableView alloc] initWithFrame:NSMakeRect(0, 0, 210, 560)];
        sidebarTable.style = NSTableViewStyleSourceList;
        sidebarTable.headerView = nil;
        sidebarTable.rowSizeStyle = NSTableViewRowSizeStyleMedium;
        sidebarTable.allowsEmptySelection = NO;
        sidebarTable.allowsMultipleSelection = NO;
        NSTableColumn* navCol = [[NSTableColumn alloc] initWithIdentifier:@"nav"];
        navCol.resizingMask = NSTableColumnAutoresizingMask;
        [sidebarTable addTableColumn:navCol];
        sidebarTable.dataSource = delegate;
        sidebarTable.delegate = delegate;
        sideScroll.documentView = sidebarTable;
        [sideRoot addSubview:sideScroll];

        [NSLayoutConstraint activateConstraints:@[
            [sideScroll.topAnchor constraintEqualToAnchor:sideRoot.topAnchor],
            [sideScroll.leadingAnchor constraintEqualToAnchor:sideRoot.leadingAnchor],
            [sideScroll.trailingAnchor constraintEqualToAnchor:sideRoot.trailingAnchor],
            [sideScroll.bottomAnchor constraintEqualToAnchor:sideRoot.bottomAnchor],
        ]];

        // 2) Standard AppKit Detail ViewController (full-height scrollable content — macOS instant-apply, no Save/Cancel footer!)
        detailVC = [[NSViewController alloc] init];
        NSView* detailRoot = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 690, 620)];
        detailVC.view = detailRoot;

        contentScroll = [[NSScrollView alloc] init];
        contentScroll.hasVerticalScroller = YES;
        contentScroll.hasHorizontalScroller = NO;
        contentScroll.drawsBackground = NO;
        contentScroll.autohidesScrollers = YES;
        contentScroll.borderType = NSNoBorder;
        contentScroll.automaticallyAdjustsContentInsets = NO;
        contentScroll.translatesAutoresizingMaskIntoConstraints = NO;
        [detailRoot addSubview:contentScroll];

        [NSLayoutConstraint activateConstraints:@[
            [contentScroll.topAnchor constraintEqualToAnchor:detailRoot.safeAreaLayoutGuide.topAnchor],
            [contentScroll.leadingAnchor constraintEqualToAnchor:detailRoot.leadingAnchor],
            [contentScroll.trailingAnchor constraintEqualToAnchor:detailRoot.trailingAnchor],
            [contentScroll.bottomAnchor constraintEqualToAnchor:detailRoot.bottomAnchor],
        ]];

        // 3) Standard NSSplitViewController wiring
        splitVC = [[NSSplitViewController alloc] init];
        NSSplitViewItem* sideItem = [NSSplitViewItem sidebarWithViewController:sidebarVC];
        sideItem.canCollapse = NO;
        sideItem.minimumThickness = 204.0;
        sideItem.maximumThickness = 236.0;
        sideItem.allowsFullHeightLayout = YES;
        sideItem.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;

        NSSplitViewItem* detailItem = [NSSplitViewItem splitViewItemWithViewController:detailVC];
        detailItem.minimumThickness = 560.0;
        detailItem.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;

        [splitVC addSplitViewItem:sideItem];
        [splitVC addSplitViewItem:detailItem];

        // 4) Window configuration
        window = [[HoverDictStandardWindow alloc] initWithContentRect:NSMakeRect(0, 0, 880, 620)
                                                            styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                                       NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView)
                                                              backing:NSBackingStoreBuffered
                                                                defer:NO];
        window.titlebarAppearsTransparent = YES;
        window.titleVisibility = NSWindowTitleHidden;
        window.toolbarStyle = NSWindowToolbarStyleUnifiedCompact;
        window.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
        window.minSize = NSMakeSize(780, 520);
        window.delegate = delegate;
        window.releasedWhenClosed = NO;

        NSToolbar* tb = [[NSToolbar alloc] initWithIdentifier:@"HoverDictSettingsToolbar"];
        tb.delegate = delegate;
        tb.allowsUserCustomization = NO;
        tb.displayMode = NSToolbarDisplayModeIconOnly;
        window.toolbar = tb;

        window.contentViewController = splitVC;
        [window setContentSize:NSMakeSize(880, 620)];
        [window center];
    }

    // -----------------------------------------------------------------------
    // macOS System Settings Grouped Form Builders
    // -----------------------------------------------------------------------

    NSStackView* createDetachedScrollStack(CGFloat widthHint,
                                           NSEdgeInsets insets,
                                           HoverDictFlippedView* __strong & outDoc) {
        const CGFloat initW = std::max<CGFloat>(520.0, widthHint);
        HoverDictFlippedView* doc = [[HoverDictFlippedView alloc] initWithFrame:NSMakeRect(0, 0, initW, 400)];
        doc.translatesAutoresizingMaskIntoConstraints = NO;

        NSStackView* stack = [[NSStackView alloc] init];
        stack.orientation = NSUserInterfaceLayoutOrientationVertical;
        stack.alignment = NSLayoutAttributeLeading;
        stack.spacing = 18.0;
        stack.edgeInsets = insets;
        stack.translatesAutoresizingMaskIntoConstraints = NO;
        [doc addSubview:stack];

        [NSLayoutConstraint activateConstraints:@[
            [stack.topAnchor constraintEqualToAnchor:doc.topAnchor],
            [stack.leadingAnchor constraintEqualToAnchor:doc.leadingAnchor],
            [stack.trailingAnchor constraintEqualToAnchor:doc.trailingAnchor],
            [stack.bottomAnchor constraintEqualToAnchor:doc.bottomAnchor],
        ]];
        outDoc = doc;
        return stack;
    }

    void mountScrollDoc(NSScrollView* scrollView,
                        HoverDictFlippedView* doc,
                        NSLayoutConstraint* __strong & ioWidthConstraint,
                        bool resetScrollTop) {
        if (!scrollView || !doc) return;
        if (scrollView.documentView != doc) {
            if (ioWidthConstraint) {
                ioWidthConstraint.active = NO;
                ioWidthConstraint = nil;
            }
            scrollView.documentView = doc;
            NSLayoutConstraint* wc = [doc.widthAnchor constraintEqualToAnchor:scrollView.contentView.widthAnchor];
            wc.active = YES;
            ioWidthConstraint = wc;
        }
        if (resetScrollTop) {
            [scrollView.contentView scrollToPoint:NSZeroPoint];
            [scrollView reflectScrolledClipView:scrollView.contentView];
        }
    }

    void pinFullWidth(NSStackView* parent, NSView* child) {
        child.translatesAutoresizingMaskIntoConstraints = NO;
        [parent addArrangedSubview:child];
        [child.leadingAnchor constraintEqualToAnchor:parent.leadingAnchor constant:parent.edgeInsets.left].active = YES;
        [child.trailingAnchor constraintEqualToAnchor:parent.trailingAnchor constant:-parent.edgeInsets.right].active = YES;
    }

    void addPageHeader(NSStackView* stack, const std::string& title, const std::string& subtitle, NSView* trailingAccessory = nil) {
        NSStackView* hdrRow = [[NSStackView alloc] init];
        hdrRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        hdrRow.alignment = NSLayoutAttributeCenterY;
        hdrRow.spacing = 12.0;

        NSStackView* titles = [[NSStackView alloc] init];
        titles.orientation = NSUserInterfaceLayoutOrientationVertical;
        titles.alignment = NSLayoutAttributeLeading;
        titles.spacing = 3.0;
        [titles setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

        NSTextField* h = [NSTextField labelWithString:macui::nsFromUtf8(title)];
        h.font = macui::uiFont(20.0, NSFontWeightBold);
        h.textColor = [NSColor labelColor];
        [titles addArrangedSubview:h];

        if (!subtitle.empty()) {
            NSTextField* sub = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(subtitle)];
            sub.font = macui::uiFont(12.5, NSFontWeightRegular);
            sub.textColor = [NSColor secondaryLabelColor];
            [sub setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [titles addArrangedSubview:sub];
        }

        [hdrRow addView:titles inGravity:NSStackViewGravityLeading];
        if (trailingAccessory) {
            [hdrRow addView:trailingAccessory inGravity:NSStackViewGravityTrailing];
        }
        pinFullWidth(stack, hdrRow);
    }

    NSStackView* beginSection(NSStackView* parent, const std::string& sectionTitle) {
        NSStackView* wrap = [[NSStackView alloc] init];
        wrap.orientation = NSUserInterfaceLayoutOrientationVertical;
        wrap.alignment = NSLayoutAttributeLeading;
        wrap.spacing = 7.0;

        if (!sectionTitle.empty()) {
            NSView* lblWrap = [[NSView alloc] init];
            lblWrap.translatesAutoresizingMaskIntoConstraints = NO;
            NSTextField* lbl = [NSTextField labelWithString:macui::nsFromUtf8(sectionTitle)];
            lbl.font = macui::uiFont(11.5, NSFontWeightSemibold);
            lbl.textColor = [NSColor secondaryLabelColor];
            lbl.translatesAutoresizingMaskIntoConstraints = NO;
            [lblWrap addSubview:lbl];
            [NSLayoutConstraint activateConstraints:@[
                [lbl.topAnchor constraintEqualToAnchor:lblWrap.topAnchor],
                [lbl.bottomAnchor constraintEqualToAnchor:lblWrap.bottomAnchor],
                [lbl.leadingAnchor constraintEqualToAnchor:lblWrap.leadingAnchor constant:6.0],
                [lbl.trailingAnchor constraintLessThanOrEqualToAnchor:lblWrap.trailingAnchor],
            ]];
            [wrap addArrangedSubview:lblWrap];
        }

        NSBox* card = macui::makeGroupedCardBox(12.0);
        NSStackView* cardStack = [[NSStackView alloc] init];
        cardStack.orientation = NSUserInterfaceLayoutOrientationVertical;
        cardStack.alignment = NSLayoutAttributeLeading;
        cardStack.spacing = 0.0;
        cardStack.translatesAutoresizingMaskIntoConstraints = NO;
        [card.contentView addSubview:cardStack];
        [NSLayoutConstraint activateConstraints:@[
            [cardStack.topAnchor constraintEqualToAnchor:card.contentView.topAnchor],
            [cardStack.bottomAnchor constraintEqualToAnchor:card.contentView.bottomAnchor],
            [cardStack.leadingAnchor constraintEqualToAnchor:card.contentView.leadingAnchor],
            [cardStack.trailingAnchor constraintEqualToAnchor:card.contentView.trailingAnchor],
        ]];

        [wrap addArrangedSubview:card];
        [card.leadingAnchor constraintEqualToAnchor:wrap.leadingAnchor].active = YES;
        [card.trailingAnchor constraintEqualToAnchor:wrap.trailingAnchor].active = YES;

        pinFullWidth(parent, wrap);
        return cardStack;
    }

    void appendCardDivider(NSStackView* cardStack) {
        NSView* holder = [[NSView alloc] init];
        holder.translatesAutoresizingMaskIntoConstraints = NO;
        NSBox* line = macui::makeHairlineSeparator();
        [holder addSubview:line];
        [NSLayoutConstraint activateConstraints:@[
            [line.topAnchor constraintEqualToAnchor:holder.topAnchor],
            [line.bottomAnchor constraintEqualToAnchor:holder.bottomAnchor],
            [line.leadingAnchor constraintEqualToAnchor:holder.leadingAnchor constant:14.0],
            [line.trailingAnchor constraintEqualToAnchor:holder.trailingAnchor constant:-14.0],
        ]];
        [cardStack addArrangedSubview:holder];
        [holder.leadingAnchor constraintEqualToAnchor:cardStack.leadingAnchor].active = YES;
        [holder.trailingAnchor constraintEqualToAnchor:cardStack.trailingAnchor].active = YES;
    }

    void appendCardRowView(NSStackView* cardStack, NSView* rowView, bool needDivider = false) {
        if (needDivider && cardStack.arrangedSubviews.count > 0) {
            appendCardDivider(cardStack);
        }
        rowView.translatesAutoresizingMaskIntoConstraints = NO;
        [cardStack addArrangedSubview:rowView];
        [rowView.leadingAnchor constraintEqualToAnchor:cardStack.leadingAnchor].active = YES;
        [rowView.trailingAnchor constraintEqualToAnchor:cardStack.trailingAnchor].active = YES;
    }

    enum class AiTestState { Hidden, Testing, Success, Error };

    void appendAiTestStatusRow(NSStackView* cardStack, CGFloat topInset = 0.0) {
        aiTestStatusRow = [[NSStackView alloc] init];
        aiTestStatusRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        aiTestStatusRow.alignment = NSLayoutAttributeCenterY;
        aiTestStatusRow.spacing = 6.0;
        aiTestStatusRow.edgeInsets = NSEdgeInsetsMake(topInset, 14.0, 10.0, 14.0);
        aiTestStatusRow.hidden = YES;

        aiTestStatusIcon = [[NSImageView alloc] initWithFrame:NSMakeRect(0, 0, 14, 14)];
        aiTestStatusIcon.translatesAutoresizingMaskIntoConstraints = NO;
        [NSLayoutConstraint activateConstraints:@[
            [aiTestStatusIcon.widthAnchor constraintEqualToConstant:14.0],
            [aiTestStatusIcon.heightAnchor constraintEqualToConstant:14.0],
        ]];

        aiTestStatusLbl = [NSTextField wrappingLabelWithString:@""];
        aiTestStatusLbl.font = macui::uiFont(12.0, NSFontWeightMedium);
        aiTestStatusLbl.textColor = [NSColor secondaryLabelColor];
        aiTestStatusLbl.selectable = YES;
        [aiTestStatusLbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [aiTestStatusLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];

        [aiTestStatusRow addArrangedSubview:aiTestStatusIcon];
        [aiTestStatusRow addArrangedSubview:aiTestStatusLbl];
        aiTestStatusRow.translatesAutoresizingMaskIntoConstraints = NO;
        [cardStack addArrangedSubview:aiTestStatusRow];
    }

    void setAiTestStatus(AiTestState state, const std::string& text) {
        if (!aiTestStatusRow || !aiTestStatusLbl) return;
        if (state == AiTestState::Hidden || text.empty()) {
            aiTestStatusLbl.stringValue = @"";
            aiTestStatusRow.hidden = YES;
            return;
        }
        NSString* symName = @"ellipsis.circle";
        NSColor* tint = [NSColor secondaryLabelColor];
        if (state == AiTestState::Success) {
            symName = @"checkmark.circle.fill";
            tint = [NSColor systemGreenColor];
        } else if (state == AiTestState::Error) {
            symName = @"exclamationmark.triangle.fill";
            tint = [NSColor systemRedColor];
        }
        if (aiTestStatusIcon) {
            NSImage* img = [NSImage imageWithSystemSymbolName:symName accessibilityDescription:nil];
            if (img) {
                NSImageSymbolConfiguration* cfg =
                    [NSImageSymbolConfiguration configurationWithPointSize:12.5 weight:NSFontWeightSemibold];
                aiTestStatusIcon.image = [img imageWithSymbolConfiguration:cfg];
                aiTestStatusIcon.contentTintColor = tint;
                aiTestStatusIcon.hidden = NO;
            } else {
                aiTestStatusIcon.hidden = YES;
            }
        }
        aiTestStatusLbl.stringValue = macui::nsFromUtf8(text);
        aiTestStatusLbl.textColor = tint;
        aiTestStatusRow.hidden = NO;
        if (aiTestStatusRow.superview && (!aiTestStatusLeading || !aiTestStatusLeading.active)) {
            aiTestStatusLeading =
                [aiTestStatusRow.leadingAnchor constraintEqualToAnchor:aiTestStatusRow.superview.leadingAnchor];
            aiTestStatusTrailing =
                [aiTestStatusRow.trailingAnchor constraintEqualToAnchor:aiTestStatusRow.superview.trailingAnchor];
            aiTestStatusLeading.active = YES;
            aiTestStatusTrailing.active = YES;
        }
    }

    void addControlRow(NSStackView* cardStack,
                       const std::string& title,
                       const std::string& subtitle,
                       NSView* trailingControl,
                       bool needDivider = true) {
        NSView* row = [[NSView alloc] init];
        row.translatesAutoresizingMaskIntoConstraints = NO;

        NSStackView* left = [[NSStackView alloc] init];
        left.orientation = NSUserInterfaceLayoutOrientationVertical;
        left.alignment = NSLayoutAttributeLeading;
        left.spacing = 2.0;
        left.translatesAutoresizingMaskIntoConstraints = NO;
        [left setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [left setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];

        NSTextField* t = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(title)];
        t.font = macui::uiFont(13.0, NSFontWeightRegular);
        t.textColor = [NSColor labelColor];
        t.alignment = NSTextAlignmentLeft;
        [t setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [t setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [left addArrangedSubview:t];
        [t.leadingAnchor constraintEqualToAnchor:left.leadingAnchor].active = YES;
        [t.trailingAnchor constraintEqualToAnchor:left.trailingAnchor].active = YES;

        if (!subtitle.empty()) {
            NSTextField* s = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(subtitle)];
            s.font = macui::uiFont(11.5, NSFontWeightRegular);
            s.textColor = [NSColor secondaryLabelColor];
            s.alignment = NSTextAlignmentLeft;
            [s setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [s setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [left addArrangedSubview:s];
            [s.leadingAnchor constraintEqualToAnchor:left.leadingAnchor].active = YES;
            [s.trailingAnchor constraintEqualToAnchor:left.trailingAnchor].active = YES;
        }

        [row addSubview:left];
        NSLayoutConstraint* minRowH = [row.heightAnchor constraintGreaterThanOrEqualToConstant:42.0];
        NSLayoutConstraint* compactRowH = [row.heightAnchor constraintEqualToConstant:42.0];
        compactRowH.priority = NSLayoutPriorityDefaultLow;

        NSMutableArray<NSLayoutConstraint*>* cons = [NSMutableArray arrayWithArray:@[
            minRowH,
            compactRowH,
            [left.leadingAnchor constraintEqualToAnchor:row.leadingAnchor constant:14.0],
            [left.topAnchor constraintGreaterThanOrEqualToAnchor:row.topAnchor constant:10.0],
            [left.bottomAnchor constraintLessThanOrEqualToAnchor:row.bottomAnchor constant:-10.0],
            [left.centerYAnchor constraintEqualToAnchor:row.centerYAnchor],
        ]];

        if (trailingControl) {
            trailingControl.translatesAutoresizingMaskIntoConstraints = NO;
            [trailingControl setContentHuggingPriority:NSLayoutPriorityDefaultHigh
                                        forOrientation:NSLayoutConstraintOrientationHorizontal];
            [trailingControl setContentCompressionResistancePriority:NSLayoutPriorityDefaultHigh
                                                      forOrientation:NSLayoutConstraintOrientationHorizontal];
            [row addSubview:trailingControl];
            [cons addObjectsFromArray:@[
                [trailingControl.trailingAnchor constraintEqualToAnchor:row.trailingAnchor constant:-14.0],
                [trailingControl.leadingAnchor constraintEqualToAnchor:left.trailingAnchor constant:14.0],
                [trailingControl.centerYAnchor constraintEqualToAnchor:row.centerYAnchor],
                [trailingControl.topAnchor constraintGreaterThanOrEqualToAnchor:row.topAnchor constant:8.0],
                [trailingControl.bottomAnchor constraintLessThanOrEqualToAnchor:row.bottomAnchor constant:-8.0],
            ]];
        } else {
            [cons addObject:[left.trailingAnchor constraintEqualToAnchor:row.trailingAnchor constant:-14.0]];
        }
        [NSLayoutConstraint activateConstraints:cons];
        appendCardRowView(cardStack, row, needDivider);
    }

    NSSwitch* addSwitchRow(NSStackView* cardStack,
                           const std::string& title,
                           const std::string& subtitle,
                           bool isOn,
                           bool needDivider = true,
                           SEL customAction = nil) {
        NSSwitch* sw = [[NSSwitch alloc] init];
        sw.state = isOn ? NSControlStateValueOn : NSControlStateValueOff;
        sw.target = delegate;
        sw.action = customAction ? customAction : @selector(onSwitchChanged:);
        addControlRow(cardStack, title, subtitle, sw, needDivider);
        return sw;
    }

    NSTextField* addNumberRow(NSStackView* cardStack,
                              const std::string& title,
                              const std::string& subtitle,
                              const std::string& val,
                              const std::string& unit = "",
                              bool needDivider = true) {
        NSStackView* right = [[NSStackView alloc] init];
        right.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        right.alignment = NSLayoutAttributeCenterY;
        right.spacing = 6.0;

        NSTextField* tf = [[NSTextField alloc] init];
        tf.stringValue = macui::nsFromUtf8(val);
        tf.alignment = NSTextAlignmentRight;
        tf.font = macui::uiFont(13.0, NSFontWeightRegular);
        tf.bezelStyle = NSTextFieldRoundedBezel;
        tf.delegate = delegate;
        [tf.widthAnchor constraintEqualToConstant:82.0].active = YES;
        [right addArrangedSubview:tf];

        if (!unit.empty()) {
            NSTextField* u = [NSTextField labelWithString:macui::nsFromUtf8(unit)];
            u.font = macui::uiFont(12.0, NSFontWeightRegular);
            u.textColor = [NSColor secondaryLabelColor];
            [right addArrangedSubview:u];
        }
        addControlRow(cardStack, title, subtitle, right, needDivider);
        return tf;
    }

    NSTextField* addFullWidthInputRow(NSStackView* cardStack,
                                      const std::string& label,
                                      const std::string& val,
                                      const std::string& placeholder,
                                      bool secure = false,
                                      bool needDivider = true) {
        NSStackView* row = [[NSStackView alloc] init];
        row.orientation = NSUserInterfaceLayoutOrientationVertical;
        row.alignment = NSLayoutAttributeLeading;
        row.spacing = 5.0;
        row.edgeInsets = NSEdgeInsetsMake(10, 14, 11, 14);

        NSTextField* lbl = [NSTextField labelWithString:macui::nsFromUtf8(label)];
        lbl.font = macui::uiFont(12.0, NSFontWeightMedium);
        lbl.textColor = [NSColor secondaryLabelColor];
        [row addArrangedSubview:lbl];

        NSTextField* tf = secure ? [[NSSecureTextField alloc] init] : [[NSTextField alloc] init];
        tf.stringValue = macui::nsFromUtf8(val);
        tf.placeholderString = macui::nsFromUtf8(placeholder);
        tf.font = macui::uiFont(13.0, NSFontWeightRegular);
        tf.bezelStyle = NSTextFieldRoundedBezel;
        tf.delegate = delegate;
        tf.translatesAutoresizingMaskIntoConstraints = NO;
        [row addArrangedSubview:tf];
        [tf.leadingAnchor constraintEqualToAnchor:row.leadingAnchor constant:14.0].active = YES;
        [tf.trailingAnchor constraintEqualToAnchor:row.trailingAnchor constant:-14.0].active = YES;

        appendCardRowView(cardStack, row, needDivider);
        return tf;
    }

    void presentActiveTab(bool forceSidebarReload = false, bool resetScrollTop = false) {
        refreshChromeLocalization(forceSidebarReload);
        macui::applyWindowAppearanceForTheme(window, draft.theme);
        if (modelLibWindow) macui::applyWindowAppearanceForTheme(modelLibWindow, draft.theme);
        if (dictCatalogWindow) macui::applyWindowAppearanceForTheme(dictCatalogWindow, draft.theme);
        if (sysDictWindow) macui::applyWindowAppearanceForTheme(sysDictWindow, draft.theme);

        const int tab = std::clamp(activeTab, 0, 4);
        activeTab = tab;
        if (!tabDirty[tab] && tabDocs[tab] != nil) {
            mountScrollDoc(contentScroll, tabDocs[tab], activeDocWidthConstraint, resetScrollTop);
            return;
        }

        clearTabControlRefs(tab);
        HoverDictFlippedView* doc = nil;
        const CGFloat wHint = contentScroll ? contentScroll.contentView.bounds.size.width : 640.0;
        NSStackView* stack = createDetachedScrollStack(wHint, NSEdgeInsetsMake(8, 28, 28, 28), doc);
        if (tab == 0) buildTabGeneral(stack);
        else if (tab == 1) buildTabLanguages(stack);
        else if (tab == 2) buildTabAiSetup(stack);
        else if (tab == 3) buildTabDictionaries(stack);
        else buildTabAbout(stack);

        tabDocs[tab] = doc;
        tabDirty[tab] = false;
        mountScrollDoc(contentScroll, doc, activeDocWidthConstraint, true);
    }

    void rebuildActiveTab(bool forceSidebarReload = false) {
        const int tab = std::clamp(activeTab, 0, 4);
        tabDirty[tab] = true;
        if (tab == 2) tabDirty[1] = true; // Tab 1 displays a passive summary of the active TTS engine
        presentActiveTab(forceSidebarReload, true);
    }

    // -----------------------------------------------------------------------
    // Tab 0: General (Common Settings — Top Tab)
    // -----------------------------------------------------------------------
    void buildTabGeneral(NSStackView* stack) {
        UiLang lang = currentLang();
        addPageHeader(stack, trUtf8(lang, StrId::SetHdrGenTitle), trUtf8(lang, StrId::SetHdrGenSub));

        // Section 1: Hover Trigger (& Touchpad Look Up on touchpad-capable devices)
        NSStackView* trigCard = beginSection(stack, trUtf8(lang, StrId::SetSecHoverTrigger));

        const auto tpCaps = cachedTpCaps;
        bool hasPrevRow = false;
        if (tpCaps.hasTouchpad) {
            NSPopUpButton* tpPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
            [tpPop.widthAnchor constraintLessThanOrEqualToConstant:290.0].active = YES;
            auto addTpItem = [&](StrId sid, TouchpadLookupMode mode) {
                [tpPop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, sid))];
                tpPop.lastItem.tag = static_cast<NSInteger>(mode);
            };
            addTpItem(tpCaps.supportsForceClick ? StrId::SetTrackpadQuickLook : StrId::SetTrackpadThreeFingerTap,
                      TouchpadLookupMode::ThreeFingerOrForce);
            if (tpCaps.supportsForceClick) {
                addTpItem(StrId::SetTrackpadForceClick, TouchpadLookupMode::ForceClickOnly);
            }
            addTpItem(StrId::SetTrackpadOff, TouchpadLookupMode::Off);
            auto curMode = parseTouchpadLookupMode(draft.trackpadLookupGesture);
            if (curMode == TouchpadLookupMode::ForceClickOnly && !tpCaps.supportsForceClick) {
                curMode = TouchpadLookupMode::Off;
            }
            [tpPop selectItemWithTag:static_cast<NSInteger>(curMode)];
            tpPop.target = delegate;
            tpPop.action = @selector(onTrackpadGestureChanged:);
            addControlRow(trigCard, trUtf8(lang, StrId::SetLblTrackpadGesture), "", tpPop, false);
            hasPrevRow = true;
        }

        NSPopUpButton* scPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        [scPop.widthAnchor constraintEqualToConstant:210.0].active = YES;
        const auto& holdPre = macHoldPresets();
        int selHold = -1;
        for (size_t i = 0; i < holdPre.size(); ++i) {
            [scPop addItemWithTitle:macui::nsFromUtf8(holdPre[i].label)];
            if (draft.shortcutVks == holdPre[i].vks) selHold = static_cast<int>(i);
        }
        if (selHold < 0) {
            [scPop addItemWithTitle:macui::nsFromUtf8(macui::formatMacShortcut(draft.shortcutVks))];
            selHold = static_cast<int>(holdPre.size());
        }
        [scPop selectItemAtIndex:selHold];
        scPop.target = delegate;
        scPop.action = @selector(onShortcutChanged:);
        addControlRow(trigCard, trUtf8(lang, StrId::SetLblHoldShortcut), "", scPop, hasPrevRow);

        holdMsTf = addNumberRow(trigCard, trUtf8(lang, StrId::SetLblHoldDelay), "", std::to_string(draft.holdMs), "ms", true);
        autoDismissSw = addSwitchRow(trigCard, trUtf8(lang, StrId::SetToggleAutoDismiss), "", draft.autoDismissOnLeave, true);
        highlightWordSw = addSwitchRow(trigCard, trUtf8(lang, StrId::SetToggleHighlightWord), "", draft.highlightPickedWord, true);

        // Section 2: Paragraph Region Translate
        NSStackView* paraCard = beginSection(stack, trUtf8(lang, StrId::SetSecParagraphTranslate));
        paraEnabledSw = addSwitchRow(paraCard, trUtf8(lang, StrId::SetToggleParaEnabledTitle), trUtf8(lang, StrId::SetToggleParaEnabledSub), draft.paragraphTranslateEnabled, false);

        NSPopUpButton* pdPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        [pdPop.widthAnchor constraintLessThanOrEqualToConstant:270.0].active = YES;
        const auto& pdPre = macDragPresets();
        int selPd = -1;
        for (size_t i = 0; i < pdPre.size(); ++i) {
            [pdPop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, pdPre[i].titleId))];
            if (draft.paragraphDragVks == pdPre[i].vks) selPd = static_cast<int>(i);
        }
        if (selPd < 0) {
            [pdPop addItemWithTitle:macui::nsFromUtf8(macui::formatMacShortcut(draft.paragraphDragVks))];
            selPd = static_cast<int>(pdPre.size());
        }
        [pdPop selectItemAtIndex:selPd];
        pdPop.target = delegate;
        pdPop.action = @selector(onParaDragChanged:);
        addControlRow(paraCard, trUtf8(lang, StrId::SetLblParaDragTrigger), "", pdPop, true);

        NSPopUpButton* psPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        [psPop.widthAnchor constraintEqualToConstant:210.0].active = YES;
        const auto& psPre = macSnipPresets();
        int selPs = -1;
        for (size_t i = 0; i < psPre.size(); ++i) {
            std::string title = (psPre[i].label[0] == '\0')
                ? std::string(trUtf8(lang, StrId::SetParaTriggerOff))
                : std::string(psPre[i].label);
            [psPop addItemWithTitle:macui::nsFromUtf8(title)];
            if (draft.paragraphShortcutVks == psPre[i].vks) selPs = static_cast<int>(i);
        }
        if (selPs < 0) {
            [psPop addItemWithTitle:macui::nsFromUtf8(macui::formatMacShortcut(draft.paragraphShortcutVks))];
            selPs = static_cast<int>(psPre.size());
        }
        [psPop selectItemAtIndex:selPs];
        psPop.target = delegate;
        psPop.action = @selector(onParaShortcutChanged:);
        addControlRow(paraCard, trUtf8(lang, StrId::SetLblParaShortcut), "", psPop, true);

        NSPopUpButton* csPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        [csPop.widthAnchor constraintEqualToConstant:210.0].active = YES;
        const auto& csPre = macCaptionPresets();
        int selCs = -1;
        for (size_t i = 0; i < csPre.size(); ++i) {
            std::string title = (csPre[i].label[0] == '\0')
                ? std::string(trUtf8(lang, StrId::SetParaTriggerOff))
                : std::string(csPre[i].label);
            [csPop addItemWithTitle:macui::nsFromUtf8(title)];
            if (draft.captionShortcutVks == csPre[i].vks) selCs = static_cast<int>(i);
        }
        if (selCs < 0) {
            [csPop addItemWithTitle:macui::nsFromUtf8(macui::formatMacShortcut(draft.captionShortcutVks))];
            selCs = static_cast<int>(csPre.size());
        }
        [csPop selectItemAtIndex:selCs];
        csPop.target = delegate;
        csPop.action = @selector(onCaptionShortcutChanged:);
        addControlRow(paraCard, trUtf8(lang, StrId::SetLblCaptionShortcut), "", csPop, true);

        // Section 3: Appearance & History
        NSStackView* appHistCard = beginSection(stack, trUtf8(lang, StrId::SetSecAppearanceHistory));

        NSSegmentedControl* thSeg = [NSSegmentedControl segmentedControlWithLabels:@[
            macui::nsFromUtf8(trUtf8(lang, StrId::Auto)),
            macui::nsFromUtf8(trUtf8(lang, StrId::Dark)),
            macui::nsFromUtf8(trUtf8(lang, StrId::Light))
        ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onThemeChanged:)];
        thSeg.selectedSegment = (draft.theme == "dark") ? 1 : ((draft.theme == "light") ? 2 : 0);
        addControlRow(appHistCard, trUtf8(lang, StrId::SetLblTheme), "", thSeg, false);

        NSSegmentedControl* capFontSeg = [NSSegmentedControl segmentedControlWithLabels:@[
            macui::nsFromUtf8(trUtf8(lang, StrId::CapColorWhite)),
            macui::nsFromUtf8(trUtf8(lang, StrId::CapColorYellow)),
            macui::nsFromUtf8(trUtf8(lang, StrId::CapColorCyan)),
            macui::nsFromUtf8(trUtf8(lang, StrId::CapColorGreen))
        ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onCapTransFontChanged:)];
        const std::string cfLow = toLowerAscii(trimAscii(draft.captionTransFontColor));
        capFontSeg.selectedSegment = (cfLow == "yellow") ? 1 : ((cfLow == "cyan") ? 2 : ((cfLow == "green") ? 3 : 0));
        addControlRow(appHistCard, trUtf8(lang, StrId::SetLblCapTransFont), "", capFontSeg, true);

        NSSegmentedControl* capBgSeg = [NSSegmentedControl segmentedControlWithLabels:@[
            macui::nsFromUtf8(trUtf8(lang, StrId::CapBgOutline)),
            macui::nsFromUtf8(trUtf8(lang, StrId::CapBgStrip)),
            macui::nsFromUtf8(trUtf8(lang, StrId::CapBgShadow))
        ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onCapTransBgChanged:)];
        const std::string cbLow = toLowerAscii(trimAscii(draft.captionTransBgStyle));
        capBgSeg.selectedSegment = (cbLow == "pill") ? 1 : ((cbLow == "shadow") ? 2 : 0);
        addControlRow(appHistCard, trUtf8(lang, StrId::SetLblCapTransBg), "", capBgSeg, true);

        historyEnabledSw = addSwitchRow(appHistCard,
                                        trUtf8(lang, StrId::SetToggleHistoryTitle),
                                        trUtf8(lang, StrId::SetToggleHistorySub),
                                        draft.historyEnabled, true);

        // Section 4: Startup & macOS Permissions
        NSStackView* sysCard = beginSection(stack, trUtf8(lang, StrId::SetSecStartup));
        launchStartupSw = addSwitchRow(sysCard, trUtf8(lang, StrId::SetToggleMacLaunchLogin), "", draft.launchAtStartup, false);
        startMinimizedSw = addSwitchRow(sysCard, trUtf8(lang, StrId::SetToggleMacStartMenuBar), "", draft.startMinimized, true);

        bool hasSc = cachedHasScreenPerm;
        bool hasAx = cachedHasAxPerm;
        std::string permStr = trFmtUtf8(
            lang, StrId::SetMacPermSummaryFmt,
            trUtf8(lang, hasSc ? StrId::MacPermGranted : StrId::MacPermMissing),
            trUtf8(lang, hasAx ? StrId::MacPermGranted : StrId::MacPermMissing));

        NSStackView* permRow = [[NSStackView alloc] init];
        permRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        permRow.alignment = NSLayoutAttributeCenterY;
        permRow.spacing = 12.0;
        permRow.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);
        NSView* badge = macui::makeSymbolBadge(
            (hasSc && hasAx) ? @"checkmark.shield.fill" : @"exclamationmark.shield.fill",
            (hasSc && hasAx) ? [NSColor systemGreenColor] : [NSColor systemOrangeColor], 26.0);
        [permRow addArrangedSubview:badge];

        NSTextField* permLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(permStr)];
        permLbl.font = macui::uiFont(12.5, NSFontWeightMedium);
        permLbl.textColor = (hasSc && hasAx) ? [NSColor systemGreenColor] : [NSColor systemOrangeColor];
        [permLbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [permLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];

        NSButton* guideBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetMacBtnPermGuide))
                                                target:delegate action:@selector(onOpenSetupGuide:)];
        macui::styleGlassButton(guideBtn, true);
        [permRow addView:permLbl inGravity:NSStackViewGravityLeading];
        [permRow addView:guideBtn inGravity:NSStackViewGravityTrailing];
        permRowView = permRow;
        permBadgeView = badge;
        permSummaryLbl = permLbl;
        appendCardRowView(sysCard, permRow, true);
    }

    // -----------------------------------------------------------------------
    // Platform-specific TTS Voice Selector & Trial Demo Popover (Native macOS)
    // -----------------------------------------------------------------------
    TtsVoicePlatform activeVoicePlatform() const {
        return resolveActiveTtsVoicePlatform(draft, installedModels);
    }

    std::string localizedVoicePlatformLabelUtf8(TtsVoicePlatform plat) const {
        UiLang lang = currentLang();
        switch (plat) {
            case TtsVoicePlatform::SystemOs:        return trUtf8(lang, StrId::SetTtsEngineSystem);
            case TtsVoicePlatform::GeminiOfficial:  return trUtf8(lang, StrId::SetCloudModeGemini);
            case TtsVoicePlatform::BailianOfficial: return trUtf8(lang, StrId::SetCloudModeBailian);
            case TtsVoicePlatform::OpenAiOfficial:  return trUtf8(lang, StrId::SetCloudModeOpenAi);
            case TtsVoicePlatform::CloudCustom:     return trUtf8(lang, StrId::SetCloudModeCustom);
            case TtsVoicePlatform::LocalKokoro:     return "Kokoro 82M";
            case TtsVoicePlatform::LocalLfmAudio:   return "LFM3-Audio 2B";
            case TtsVoicePlatform::LocalTinyVoca:   return "Tiny-Voca 4.5M";
            case TtsVoicePlatform::LocalGeneric: {
                for (const auto& tm : ttsModels) {
                    if (tm.id == draft.ai.activeTtsModelId) return tm.displayName;
                }
                return trUtf8(lang, StrId::SetRoleTts);
            }
            case TtsVoicePlatform::ExternalApi:     return trUtf8(lang, StrId::SetExtEngineApi);
        }
        return trUtf8(lang, StrId::SetTtsEngineSystem);
    }

    std::string localizedVoiceDisplayTitleUtf8(TtsVoicePlatform plat, const TtsVoiceOption& opt) const {
        UiLang lang = currentLang();
        if (opt.isAuto || opt.id.empty()) {
            if (plat == TtsVoicePlatform::SystemOs)        return trUtf8(lang, StrId::SetVoiceAutoSystem);
            if (plat == TtsVoicePlatform::BailianOfficial) return trUtf8(lang, StrId::SetVoiceAutoBailian);
            if (plat == TtsVoicePlatform::LocalKokoro)     return trUtf8(lang, StrId::SetVoiceAutoKokoro);
            return trUtf8(lang, StrId::Auto);
        }
        return opt.displayName;
    }

    std::vector<TtsVoiceOption> currentPlatformVoiceOptions(TtsVoicePlatform plat) const {
        switch (plat) {
            case TtsVoicePlatform::SystemOs:
                return buildSystemTtsVoiceOptions(cachedOsVoices);
            case TtsVoicePlatform::GeminiOfficial:
                return geminiDiscoveredVoices.empty() ? officialGeminiTtsVoices() : geminiDiscoveredVoices;
            case TtsVoicePlatform::BailianOfficial:
                return officialBailianTtsVoices();
            case TtsVoicePlatform::OpenAiOfficial:
                return officialOpenAiTtsVoices();
            case TtsVoicePlatform::CloudCustom:
                return presetVoicesForEndpointAndModel(draft.ai.cloudEndpoint, draft.ttsCloudModel);
            case TtsVoicePlatform::LocalKokoro:
                return localTtsVoicesForFamily(LocalTtsFamily::Kokoro);
            case TtsVoicePlatform::LocalLfmAudio:
                return localTtsVoicesForFamily(LocalTtsFamily::LfmAudio);
            case TtsVoicePlatform::LocalTinyVoca:
                return localTtsVoicesForFamily(LocalTtsFamily::TinyVoca);
            case TtsVoicePlatform::LocalGeneric:
                return localTtsVoicesForFamily(LocalTtsFamily::GenericLlamaTts);
            case TtsVoicePlatform::ExternalApi:
                return presetVoicesForEndpointAndModel(draft.ai.effectiveExternalTtsEndpoint(),
                                                       draft.ai.externalTtsModel);
        }
        return {};
    }

    std::string resolvedDemoLangForVoice(TtsVoicePlatform plat, const std::string& voiceId) const {
        const auto opts = currentPlatformVoiceOptions(plat);
        const auto* vo = findTtsVoiceOption(opts, voiceId);
        const auto samples = demoSamplesForContext(draft, plat, voiceId, vo ? vo->languageTag : "");
        if (!activeDemoLangCode.empty()) {
            for (const auto& s : samples) {
                if (asciiCaseInsensitiveEquals(s.langCode, activeDemoLangCode)) return s.langCode;
            }
        }
        return samples.empty() ? "en-US" : samples[0].langCode;
    }

    void refreshOsVoicesAsync() {
        if (osVoicesLoaded || osVoicesScanning) return;
        osVoicesScanning = true;
        auto token = aliveToken;
        Impl* self = this;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            std::vector<SystemTtsVoiceInfo> list = enumerateSystemTtsVoices();
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire)) return;
                self->cachedOsVoices = std::move(list);
                self->osVoicesLoaded = true;
                self->osVoicesScanning = false;
                if (self->voicePopover && self->voicePopover.isShown &&
                    self->activeVoicePlatform() == TtsVoicePlatform::SystemOs) {
                    self->rebuildVoicePopoverList();
                }
                self->tabDirty[1] = true;
                self->tabDirty[2] = true;
            });
        });
    }

    void refreshGeminiVoicesAsyncIfNeeded() {
        if (draft.ai.effectiveProvider() != AiProvider::CloudApi ||
            inferCloudApiMode(draft.ai) != CloudApiMode::GeminiOfficial) {
            return;
        }
        const std::string ep = trimAscii(draft.ai.cloudEndpoint);
        const std::string key = trimAscii(draft.ai.cloudApiKey);
        if (key.empty()) return;
        const std::string cacheKey = ep + "|" + key;
        if (cacheKey == geminiVoicesCacheKey) return;
        geminiVoicesCacheKey = cacheKey;
        auto token = aliveToken;
        Impl* self = this;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            std::vector<TtsVoiceOption> merged = fetchGeminiVoicesFromApi(ep, key, nullptr, 6000);
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire) || self->geminiVoicesCacheKey != cacheKey) return;
                if (!merged.empty()) {
                    self->geminiDiscoveredVoices = std::move(merged);
                    if (self->voicePopover && self->voicePopover.isShown &&
                        self->activeVoicePlatform() == TtsVoicePlatform::GeminiOfficial) {
                        self->rebuildVoicePopoverList();
                    }
                }
            });
        });
    }

    void showVoicePreviewErrorPopover(const std::string& err) {
        if (err.empty()) return;
        if (voicePopover && voicePopover.isShown && voicePopoverErrorLbl) {
            voicePopoverErrorLbl.stringValue = macui::nsFromUtf8(err);
            voicePopoverErrorLbl.hidden = NO;
            return;
        }
        if (!voiceInlineTryBtn || !voiceInlineTryBtn.window) return;
        if (voiceErrorPopover && voiceErrorPopover.isShown) [voiceErrorPopover close];
        NSViewController* vc = [[NSViewController alloc] init];
        NSView* box = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 280, 44)];
        NSTextField* lbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(err)];
        lbl.font = macui::uiFont(11.5, NSFontWeightMedium);
        lbl.textColor = [NSColor systemOrangeColor];
        lbl.translatesAutoresizingMaskIntoConstraints = NO;
        [box addSubview:lbl];
        [NSLayoutConstraint activateConstraints:@[
            [lbl.topAnchor constraintEqualToAnchor:box.topAnchor constant:8.0],
            [lbl.bottomAnchor constraintEqualToAnchor:box.bottomAnchor constant:-8.0],
            [lbl.leadingAnchor constraintEqualToAnchor:box.leadingAnchor constant:12.0],
            [lbl.trailingAnchor constraintEqualToAnchor:box.trailingAnchor constant:-12.0],
            [lbl.widthAnchor constraintLessThanOrEqualToConstant:260.0],
        ]];
        vc.view = box;
        voiceErrorPopover = [[NSPopover alloc] init];
        voiceErrorPopover.behavior = NSPopoverBehaviorTransient;
        voiceErrorPopover.contentViewController = vc;
        [voiceErrorPopover showRelativeToRect:voiceInlineTryBtn.bounds
                                       ofView:voiceInlineTryBtn
                                preferredEdge:NSRectEdgeMaxY];
    }

    std::string localizedTtsStyleLabelUtf8(const std::string& styleKey) const {
        UiLang lang = currentLang();
        const std::string k = normalizeTtsStyleKey(styleKey);
        if (k == "clear")    return trUtf8(lang, StrId::SetTtsStyleClear);
        if (k == "warm")     return trUtf8(lang, StrId::SetTtsStyleWarm);
        if (k == "calm")     return trUtf8(lang, StrId::SetTtsStyleCalm);
        if (k == "cheerful") return trUtf8(lang, StrId::SetTtsStyleCheerful);
        return trUtf8(lang, StrId::SetTtsStyleDefault);
    }

    void syncVoicePreviewUi() {
        UiLang lang = currentLang();
        const bool active = (previewPlaying || previewLoading);
        if (voiceInlineTryBtn) {
            voiceInlineTryBtn.title = macui::nsFromUtf8(trUtf8(lang, active ? StrId::SetBtnVoiceStop : StrId::SetBtnVoiceTry));
            voiceInlineTryBtn.image = [NSImage imageWithSystemSymbolName:(active ? @"stop.fill" : @"play.fill")
                                                accessibilityDescription:nil];
        }
        if (voicePopoverErrorLbl) {
            voicePopoverErrorLbl.stringValue = macui::nsFromUtf8(previewErrorText);
            voicePopoverErrorLbl.hidden = previewErrorText.empty() ? YES : NO;
        }
        if (voicePopoverPlayBtns) {
            for (NSUInteger i = 0; i < voicePopoverPlayBtns.count && i < voicePopoverOptions.size(); ++i) {
                NSButton* pb = voicePopoverPlayBtns[i];
                const bool isThis = active && (voicePopoverOptions[i].id == previewVoiceId);
                NSString* sym = (isThis && previewPlaying) ? @"stop.fill"
                              : ((isThis && previewLoading) ? @"ellipsis" : @"play.fill");
                pb.image = [NSImage imageWithSystemSymbolName:sym accessibilityDescription:nil];
                pb.contentTintColor = isThis ? [NSColor controlAccentColor] : [NSColor secondaryLabelColor];
            }
        }
    }

    void stopVoicePreview() {
        ++activePreviewGen;
        previewPlaying = false;
        previewLoading = false;
        previewVoiceId.clear();
        previewErrorText.clear();
        if (onCancelPreviewTts) onCancelPreviewTts();
        syncVoicePreviewUi();
    }

    void closeVoicePopover() {
        if (voicePopover && voicePopover.isShown) {
            [voicePopover close];
        }
        if (voiceErrorPopover && voiceErrorPopover.isShown) {
            [voiceErrorPopover close];
        }
    }

    void toggleVoicePreview(const std::string& overrideVoiceId, bool useOverride) {
        captureCurrentTabInputs();
        const TtsVoicePlatform plat = activeVoicePlatform();
        const std::string targetVoice = useOverride ? overrideVoiceId : getConfiguredTtsVoice(draft, plat);

        if ((previewPlaying || previewLoading) && (!useOverride || previewVoiceId == targetVoice)) {
            stopVoicePreview();
            return;
        }
        if (!onPreviewTts) return;

        const std::string demoLang = resolvedDemoLangForVoice(plat, targetVoice);
        const TtsDemoSample& sample = findDemoSampleByLangCode(demoLang, draft.ttsAccent);

        TtsPreviewRequest req;
        req.text = sample.sampleText;
        req.langHint = sample.langCode;
        req.accent = (sample.langCode == "en-GB") ? "uk"
                   : ((sample.langCode == "en-US") ? "us" : draft.ttsAccent);

        AppConfig previewCfg = draft;
        previewCfg.ttsAccent = req.accent;
        setConfiguredTtsVoice(previewCfg, plat, targetVoice);

        if (plat == TtsVoicePlatform::SystemOs) {
            req.engine = TtsPreviewRequest::Engine::System;
            req.systemVoiceId = targetVoice;
            req.systemSpeed = getConfiguredTtsSpeed(previewCfg, TtsVoicePlatform::SystemOs);
            req.systemPitch = getConfiguredTtsPitch(previewCfg, TtsVoicePlatform::SystemOs);
        } else if (plat == TtsVoicePlatform::LocalKokoro ||
                   plat == TtsVoicePlatform::LocalLfmAudio ||
                   plat == TtsVoicePlatform::LocalTinyVoca ||
                   plat == TtsVoicePlatform::LocalGeneric) {
            req.engine = TtsPreviewRequest::Engine::Local;
            req.localCfg = TtsLocalConfig::fromAppConfig(previewCfg, installedModels);
            req.localCfg.voiceHint = targetVoice;
        } else {
            req.engine = TtsPreviewRequest::Engine::Cloud;
            req.cloudCfg = TtsCloudConfig::fromAppConfig(previewCfg);
            if (!targetVoice.empty()) req.cloudCfg.voice = targetVoice;
        }

        previewVoiceId = targetVoice;
        previewLoading = (req.engine != TtsPreviewRequest::Engine::System);
        previewPlaying = !previewLoading;
        previewErrorText.clear();
        syncVoicePreviewUi();

        const uint64_t uiGen = ++activePreviewGen;
        auto token = aliveToken;
        Impl* self = this;
        onPreviewTts(req, [token, self, uiGen](uint64_t, bool playing, bool loading, const std::string& err) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire) || self->activePreviewGen != uiGen) return;
                self->previewPlaying = playing;
                self->previewLoading = loading;
                if (!err.empty()) {
                    self->previewVoiceId.clear();
                    self->previewErrorText = err;
                    self->syncVoicePreviewUi();
                    self->showVoicePreviewErrorPopover(err);
                    return;
                }
                if (!playing && !loading) {
                    self->previewVoiceId.clear();
                }
                self->syncVoicePreviewUi();
            });
        });
    }

    void rebuildVoicePopoverList() {
        if (!voicePopoverScroll) return;
        UiLang lang = currentLang();
        const TtsVoicePlatform plat = activeVoicePlatform();
        const std::string curVoice = getConfiguredTtsVoice(draft, plat);
        voicePopoverOptions = currentPlatformVoiceOptions(plat);
        voicePopoverPlayBtns = [NSMutableArray array];

        HoverDictFlippedView* doc = [[HoverDictFlippedView alloc] initWithFrame:NSMakeRect(0, 0, 360, 10)];
        doc.translatesAutoresizingMaskIntoConstraints = NO;
        NSStackView* stack = [[NSStackView alloc] init];
        stack.orientation = NSUserInterfaceLayoutOrientationVertical;
        stack.alignment = NSLayoutAttributeLeading;
        stack.spacing = 2.0;
        stack.edgeInsets = NSEdgeInsetsMake(6, 8, 8, 8);
        stack.translatesAutoresizingMaskIntoConstraints = NO;
        [doc addSubview:stack];
        [NSLayoutConstraint activateConstraints:@[
            [stack.topAnchor constraintEqualToAnchor:doc.topAnchor],
            [stack.bottomAnchor constraintEqualToAnchor:doc.bottomAnchor],
            [stack.leadingAnchor constraintEqualToAnchor:doc.leadingAnchor],
            [stack.trailingAnchor constraintEqualToAnchor:doc.trailingAnchor],
        ]];

        for (size_t i = 0; i < voicePopoverOptions.size(); ++i) {
            const auto& opt = voicePopoverOptions[i];
            const bool selected = asciiCaseInsensitiveEquals(trimAscii(opt.id), trimAscii(curVoice));

            NSStackView* row = [[NSStackView alloc] init];
            row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            row.alignment = NSLayoutAttributeCenterY;
            row.spacing = 8.0;
            row.edgeInsets = NSEdgeInsetsMake(6, 8, 6, 8);
            row.wantsLayer = YES;
            row.layer.cornerRadius = 7.0;
            if (selected) {
                row.layer.backgroundColor = [[NSColor controlAccentColor] colorWithAlphaComponent:0.13].CGColor;
            }

            HoverDictRowClickView* clickArea = [[HoverDictRowClickView alloc] init];
            clickArea.target = delegate;
            clickArea.action = @selector(onVoicePopoverSelectRow:);
            clickArea.rowTag = static_cast<NSInteger>(i);
            clickArea.translatesAutoresizingMaskIntoConstraints = NO;
            [clickArea setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

            NSStackView* leftCol = [[NSStackView alloc] init];
            leftCol.orientation = NSUserInterfaceLayoutOrientationVertical;
            leftCol.alignment = NSLayoutAttributeLeading;
            leftCol.spacing = 1.5;
            leftCol.translatesAutoresizingMaskIntoConstraints = NO;

            std::string titleStr = localizedVoiceDisplayTitleUtf8(plat, opt);
            if (selected) titleStr = "\xE2\x9C\x93 " + titleStr;
            NSTextField* titleLbl = [NSTextField labelWithString:macui::nsFromUtf8(titleStr)];
            titleLbl.font = macui::uiFont(12.5, selected ? NSFontWeightSemibold : NSFontWeightMedium);
            titleLbl.textColor = selected ? [NSColor controlAccentColor] : [NSColor labelColor];
            titleLbl.lineBreakMode = NSLineBreakByTruncatingTail;
            [leftCol addArrangedSubview:titleLbl];

            std::string subStr = wideToUtf8(localizedTtsVoiceSubtitle(
                lang, formatTtsVoiceGender(opt.gender), opt.styleTag, opt.languageTag, opt.isAuto));
            if (!subStr.empty()) {
                NSTextField* subLbl = [NSTextField labelWithString:macui::nsFromUtf8(subStr)];
                subLbl.font = macui::uiFont(11.0, NSFontWeightRegular);
                subLbl.textColor = [NSColor secondaryLabelColor];
                subLbl.lineBreakMode = NSLineBreakByTruncatingTail;
                [leftCol addArrangedSubview:subLbl];
            }

            [clickArea addSubview:leftCol];
            [NSLayoutConstraint activateConstraints:@[
                [leftCol.topAnchor constraintEqualToAnchor:clickArea.topAnchor],
                [leftCol.bottomAnchor constraintEqualToAnchor:clickArea.bottomAnchor],
                [leftCol.leadingAnchor constraintEqualToAnchor:clickArea.leadingAnchor],
                [leftCol.trailingAnchor constraintEqualToAnchor:clickArea.trailingAnchor],
            ]];

            NSButton* playBtn = [NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:@"play.fill" accessibilityDescription:nil]
                                                   target:delegate
                                                   action:@selector(onVoicePopoverPlayRow:)];
            playBtn.tag = static_cast<NSInteger>(i);
            playBtn.bezelStyle = NSBezelStyleInline;
            playBtn.bordered = YES;
            [playBtn.widthAnchor constraintEqualToConstant:30.0].active = YES;
            [playBtn.heightAnchor constraintEqualToConstant:24.0].active = YES;
            [voicePopoverPlayBtns addObject:playBtn];

            [row addView:clickArea inGravity:NSStackViewGravityLeading];
            [row addView:playBtn inGravity:NSStackViewGravityTrailing];
            [stack addArrangedSubview:row];
            [row.widthAnchor constraintEqualToAnchor:stack.widthAnchor constant:-16.0].active = YES;
        }

        mountScrollDoc(voicePopoverScroll, doc, voicePopoverDocWidthConstraint, true);
        syncVoicePreviewUi();
    }

    void openVoicePopoverAnchoredTo(NSView* anchor) {
        if (!anchor) return;
        if (voicePopover && voicePopover.isShown) {
            [voicePopover close];
            return;
        }
        captureCurrentTabInputs();
        UiLang lang = currentLang();
        const TtsVoicePlatform plat = activeVoicePlatform();
        if (plat == TtsVoicePlatform::SystemOs && !osVoicesLoaded) refreshOsVoicesAsync();
        if (plat == TtsVoicePlatform::GeminiOfficial) refreshGeminiVoicesAsyncIfNeeded();

        const std::string curVoice = getConfiguredTtsVoice(draft, plat);
        const auto opts = currentPlatformVoiceOptions(plat);
        const auto* curVo = findTtsVoiceOption(opts, curVoice);
        const std::string curDemoLang = resolvedDemoLangForVoice(plat, curVoice);
        voicePopoverDemos = demoSamplesForContext(draft, plat, curVoice, curVo ? curVo->languageTag : "");

        NSViewController* vc = [[NSViewController alloc] init];
        NSView* root = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 390, 400)];
        vc.view = root;

        NSStackView* hdr = [[NSStackView alloc] init];
        hdr.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        hdr.alignment = NSLayoutAttributeCenterY;
        hdr.spacing = 8.0;
        hdr.edgeInsets = NSEdgeInsetsMake(10, 12, 8, 12);
        hdr.translatesAutoresizingMaskIntoConstraints = NO;

        NSTextField* titleLbl = [NSTextField labelWithString:macui::nsFromUtf8(
            trFmtUtf8(lang, StrId::SetVoicePlatformFmt, localizedVoicePlatformLabelUtf8(plat)))];
        titleLbl.font = macui::uiFont(12.5, NSFontWeightSemibold);
        titleLbl.textColor = [NSColor labelColor];
        [titleLbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

        NSTextField* demoLbl = [NSTextField labelWithString:macui::nsFromUtf8(
            std::string(trUtf8(lang, StrId::SetVoiceDemoLabel)) + ":")];
        demoLbl.font = macui::uiFont(11.5, NSFontWeightMedium);
        demoLbl.textColor = [NSColor secondaryLabelColor];

        voicePopoverDemoPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        voicePopoverDemoPop.controlSize = NSControlSizeSmall;
        int selDemo = 0;
        for (size_t i = 0; i < voicePopoverDemos.size(); ++i) {
            std::string lbl = wideToUtf8(localizedDemoLanguageName(lang, voicePopoverDemos[i].langCode));
            if (voicePopoverDemos[i].isTargetLang) lbl += " \xE2\x98\x85";
            [voicePopoverDemoPop addItemWithTitle:macui::nsFromUtf8(lbl)];
            if (asciiCaseInsensitiveEquals(voicePopoverDemos[i].langCode, curDemoLang)) {
                selDemo = static_cast<int>(i);
            }
        }
        [voicePopoverDemoPop selectItemAtIndex:selDemo];
        voicePopoverDemoPop.target = delegate;
        voicePopoverDemoPop.action = @selector(onVoiceDemoLangChanged:);

        [hdr addView:titleLbl inGravity:NSStackViewGravityLeading];
        [hdr addView:demoLbl inGravity:NSStackViewGravityTrailing];
        [hdr addView:voicePopoverDemoPop inGravity:NSStackViewGravityTrailing];

        NSBox* topDiv = [[NSBox alloc] init];
        topDiv.boxType = NSBoxSeparator;
        topDiv.translatesAutoresizingMaskIntoConstraints = NO;

        voicePopoverScroll = [[NSScrollView alloc] init];
        voicePopoverScroll.drawsBackground = NO;
        voicePopoverScroll.hasVerticalScroller = YES;
        voicePopoverScroll.autohidesScrollers = YES;
        voicePopoverScroll.borderType = NSNoBorder;
        voicePopoverScroll.translatesAutoresizingMaskIntoConstraints = NO;
        voicePopoverDocWidthConstraint = nil;

        voicePopoverErrorLbl = [NSTextField wrappingLabelWithString:@""];
        voicePopoverErrorLbl.font = macui::uiFont(11.0, NSFontWeightMedium);
        voicePopoverErrorLbl.textColor = [NSColor systemOrangeColor];
        voicePopoverErrorLbl.hidden = YES;
        voicePopoverErrorLbl.translatesAutoresizingMaskIntoConstraints = NO;

        [root addSubview:hdr];
        [root addSubview:topDiv];
        [root addSubview:voicePopoverScroll];
        [root addSubview:voicePopoverErrorLbl];
        [NSLayoutConstraint activateConstraints:@[
            [hdr.topAnchor constraintEqualToAnchor:root.topAnchor],
            [hdr.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [hdr.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [topDiv.topAnchor constraintEqualToAnchor:hdr.bottomAnchor],
            [topDiv.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [topDiv.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [voicePopoverScroll.topAnchor constraintEqualToAnchor:topDiv.bottomAnchor],
            [voicePopoverScroll.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [voicePopoverScroll.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [voicePopoverScroll.bottomAnchor constraintEqualToAnchor:voicePopoverErrorLbl.topAnchor constant:-4.0],
            [voicePopoverErrorLbl.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:12.0],
            [voicePopoverErrorLbl.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-12.0],
            [voicePopoverErrorLbl.bottomAnchor constraintEqualToAnchor:root.bottomAnchor constant:-8.0],
        ]];

        rebuildVoicePopoverList();

        voicePopover = [[NSPopover alloc] init];
        voicePopover.behavior = NSPopoverBehaviorTransient;
        voicePopover.contentSize = NSMakeSize(390, 400);
        voicePopover.contentViewController = vc;
        [voicePopover showRelativeToRect:anchor.bounds ofView:anchor preferredEdge:NSRectEdgeMaxY];
    }

    void appendVoiceSelectorRow(NSStackView* cardStack,
                                bool isCustomEditable,
                                NSTextField** outCustomTf,
                                const std::string& customValue,
                                const std::string& customPlaceholder,
                                bool needDivider = true) {
        UiLang lang = currentLang();
        const TtsVoicePlatform plat = activeVoicePlatform();
        const std::string title = trFmtUtf8(lang, StrId::SetVoicePlatformFmt, localizedVoicePlatformLabelUtf8(plat));
        const bool active = (previewPlaying || previewLoading);

        if (isCustomEditable) {
            NSStackView* col = [[NSStackView alloc] init];
            col.orientation = NSUserInterfaceLayoutOrientationVertical;
            col.alignment = NSLayoutAttributeLeading;
            col.spacing = 6.0;
            col.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);

            NSTextField* lbl = [NSTextField labelWithString:macui::nsFromUtf8(title)];
            lbl.font = macui::uiFont(12.5, NSFontWeightMedium);
            lbl.textColor = [NSColor labelColor];
            [col addArrangedSubview:lbl];

            NSStackView* row = [[NSStackView alloc] init];
            row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            row.alignment = NSLayoutAttributeCenterY;
            row.spacing = 8.0;
            row.translatesAutoresizingMaskIntoConstraints = NO;

            NSTextField* tf = [[NSTextField alloc] init];
            tf.stringValue = macui::nsFromUtf8(customValue);
            tf.placeholderString = macui::nsFromUtf8(customPlaceholder);
            tf.font = macui::uiFont(12.5, NSFontWeightRegular);
            tf.bezelStyle = NSTextFieldRoundedBezel;
            tf.delegate = delegate;
            [tf setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
            if (outCustomTf) *outCustomTf = tf;

            NSButton* preBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(std::string(trUtf8(lang, StrId::SetBtnVoicePresets)) + " \xE2\x96\xBE")
                                                  target:delegate action:@selector(onOpenVoicePopover:)];
            macui::styleGlassButton(preBtn, true);

            NSButton* tryBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, active ? StrId::SetBtnVoiceStop : StrId::SetBtnVoiceTry))
                                                   image:[NSImage imageWithSystemSymbolName:(active ? @"stop.fill" : @"play.fill") accessibilityDescription:nil]
                                                  target:delegate action:@selector(onVoicePreviewCurrent:)];
            tryBtn.imagePosition = NSImageLeading;
            macui::styleGlassButton(tryBtn, true);
            voiceInlineTryBtn = tryBtn;

            [row addArrangedSubview:tf];
            [row addArrangedSubview:preBtn];
            [row addArrangedSubview:tryBtn];
            [col addArrangedSubview:row];
            [row.widthAnchor constraintEqualToAnchor:col.widthAnchor constant:-28.0].active = YES;

            appendCardRowView(cardStack, col, needDivider);
        } else {
            const std::string curVoice = getConfiguredTtsVoice(draft, plat);
            const auto opts = currentPlatformVoiceOptions(plat);
            const auto* vo = findTtsVoiceOption(opts, curVoice);
            const std::string vDisp = vo
                ? localizedVoiceDisplayTitleUtf8(plat, *vo)
                : (curVoice.empty() ? std::string(trUtf8(lang, StrId::Auto)) : curVoice);
            const std::string vSub = vo
                ? wideToUtf8(localizedTtsVoiceSubtitle(
                    lang, formatTtsVoiceGender(vo->gender), vo->styleTag, vo->languageTag, vo->isAuto))
                : std::string(trUtf8(lang, StrId::SetLblTtsCloudVoice));

            NSStackView* right = [[NSStackView alloc] init];
            right.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            right.alignment = NSLayoutAttributeCenterY;
            right.spacing = 8.0;

            NSButton* pickBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(vDisp + " \xE2\x96\xBE")
                                                   target:delegate action:@selector(onOpenVoicePopover:)];
            macui::styleGlassButton(pickBtn, true);
            [pickBtn.widthAnchor constraintGreaterThanOrEqualToConstant:156.0].active = YES;

            NSButton* tryBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, active ? StrId::SetBtnVoiceStop : StrId::SetBtnVoiceTry))
                                                   image:[NSImage imageWithSystemSymbolName:(active ? @"stop.fill" : @"play.fill") accessibilityDescription:nil]
                                                  target:delegate action:@selector(onVoicePreviewCurrent:)];
            tryBtn.imagePosition = NSImageLeading;
            macui::styleGlassButton(tryBtn, true);
            voiceInlineTryBtn = tryBtn;

            [right addArrangedSubview:pickBtn];
            [right addArrangedSubview:tryBtn];
            addControlRow(cardStack, title, vSub, right, needDivider);
        }

        // Platform-specific extra TTS API configuration rows (Speed + Pitch or Delivery Style)
        const TtsPlatformExtraCaps caps = ttsPlatformExtraCaps(plat);
        if (caps.supportsSpeed) {
            NSPopUpButton* spdPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
            [spdPop.widthAnchor constraintEqualToConstant:124.0].active = YES;
            const auto& presets = ttsSpeedPresets();
            for (double s : presets) {
                [spdPop addItemWithTitle:macui::nsFromUtf8(formatTtsSpeedLabel(s))];
            }
            [spdPop selectItemAtIndex:findTtsSpeedPresetIdx(getConfiguredTtsSpeed(draft, plat))];
            spdPop.target = delegate;
            spdPop.action = @selector(onTtsSpeedChanged:);
            addControlRow(cardStack, trUtf8(lang, StrId::SetLblTtsSpeed), "", spdPop, true);
        }
        if (caps.supportsPitch) {
            NSSegmentedControl* pitSeg = [NSSegmentedControl segmentedControlWithLabels:@[
                macui::nsFromUtf8(trUtf8(lang, StrId::SetTtsPitchLow)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetTtsPitchNormal)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetTtsPitchHigh))
            ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onTtsPitchChanged:)];
            pitSeg.selectedSegment = findTtsPitchPresetIdx(getConfiguredTtsPitch(draft, plat));
            addControlRow(cardStack, trUtf8(lang, StrId::SetLblTtsPitch), "", pitSeg, true);
        }
        if (caps.supportsStyle) {
            NSPopUpButton* styPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
            [styPop.widthAnchor constraintEqualToConstant:180.0].active = YES;
            for (const auto& k : ttsStylePresets()) {
                [styPop addItemWithTitle:macui::nsFromUtf8(localizedTtsStyleLabelUtf8(k))];
            }
            [styPop selectItemAtIndex:findTtsStylePresetIdx(getConfiguredTtsStyle(draft, plat))];
            styPop.target = delegate;
            styPop.action = @selector(onTtsStyleChanged:);
            addControlRow(cardStack, trUtf8(lang, StrId::SetLblTtsStyle), "", styPop, true);
        }
    }

    // -----------------------------------------------------------------------
    // Tab 1: Languages
    // -----------------------------------------------------------------------
    void buildTabLanguages(NSStackView* stack) {
        UiLang lang = currentLang();
        addPageHeader(stack, trUtf8(lang, StrId::SetHdrLangTitle), trUtf8(lang, StrId::SetHdrLangSub));

        // Section 1: Interface & Translation
        NSStackView* langCard = beginSection(stack, trUtf8(lang, StrId::SetSecLangDisplay));

        NSPopUpButton* uiPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        [uiPop.widthAnchor constraintEqualToConstant:250.0].active = YES;
        const auto& uiPre = uiLanguagePresets();
        int selUi = 0;
        for (size_t i = 0; i < uiPre.size(); ++i) {
            std::string lbl = (i == 0) ? wideToUtf8(localizedUiLangAutoLabel(lang)) : wideToUtf8(uiPre[i].nativeLabel);
            [uiPop addItemWithTitle:macui::nsFromUtf8(lbl)];
            if (draft.uiLanguage == uiPre[i].code) selUi = static_cast<int>(i);
        }
        [uiPop selectItemAtIndex:selUi];
        uiPop.target = delegate;
        uiPop.action = @selector(onUiLangChanged:);
        addControlRow(langCard, trUtf8(lang, StrId::SetLblUiLanguage), "", uiPop, false);

        NSPopUpButton* tgtPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        [tgtPop.widthAnchor constraintEqualToConstant:250.0].active = YES;
        const auto& tgtPre = targetLanguagePresets();
        int selT = 0;
        for (size_t i = 0; i < tgtPre.size(); ++i) {
            [tgtPop addItemWithTitle:macui::nsFromUtf8(wideToUtf8(tgtPre[i].label))];
            if (draft.targetLanguage == tgtPre[i].value) selT = static_cast<int>(i);
        }
        [tgtPop selectItemAtIndex:selT];
        tgtPop.target = delegate;
        tgtPop.action = @selector(onTargetLangChanged:);
        addControlRow(langCard, trUtf8(lang, StrId::SetLblTargetLanguage), "", tgtPop, true);

        // Section 2: Prioritized Lookup Languages — crisp 4-column NSGridView
        NSStackView* lookupCard = beginSection(stack, trUtf8(lang, StrId::SetSecLangLookup));
        NSStackView* srcRow = [[NSStackView alloc] init];
        srcRow.orientation = NSUserInterfaceLayoutOrientationVertical;
        srcRow.alignment = NSLayoutAttributeLeading;
        srcRow.spacing = 8.0;
        srcRow.edgeInsets = NSEdgeInsetsMake(11, 14, 13, 14);

        NSTextField* slLbl = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::SetLblSourceLanguages))];
        slLbl.font = macui::uiFont(13.0, NSFontWeightRegular);
        slLbl.textColor = [NSColor labelColor];
        [srcRow addArrangedSubview:slLbl];

        NSTextField* slHint = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::SetSourceLangHint))];
        slHint.font = macui::uiFont(11.5, NSFontWeightRegular);
        slHint.textColor = [NSColor secondaryLabelColor];
        [slHint setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [srcRow addArrangedSubview:slHint];

        const auto& srcPre = sourceLanguagePresets();
        NSMutableArray<NSArray<NSView*>*>* gridRows = [NSMutableArray array];
        for (size_t r = 0; r < srcPre.size(); r += 4) {
            NSMutableArray<NSView*>* cells = [NSMutableArray array];
            for (size_t c = 0; c < 4; ++c) {
                size_t idx = r + c;
                if (idx < srcPre.size()) {
                    NSButton* cb = [NSButton checkboxWithTitle:macui::nsFromUtf8(wideToUtf8(srcPre[idx].nativeLabel))
                                                        target:delegate action:@selector(onSourceLangToggle:)];
                    cb.tag = static_cast<NSInteger>(idx);
                    bool on = std::find(draft.sourceLanguages.begin(), draft.sourceLanguages.end(),
                                        std::string(srcPre[idx].code)) != draft.sourceLanguages.end();
                    cb.state = on ? NSControlStateValueOn : NSControlStateValueOff;
                    [cells addObject:cb];
                } else {
                    [cells addObject:[NSGridCell emptyContentView]];
                }
            }
            [gridRows addObject:cells];
        }
        NSGridView* langGrid = [NSGridView gridViewWithViews:gridRows];
        langGrid.rowSpacing = 8.0;
        langGrid.columnSpacing = 14.0;
        langGrid.xPlacement = NSGridCellPlacementLeading;
        langGrid.yPlacement = NSGridCellPlacementCenter;
        for (NSInteger c = 0; c < langGrid.numberOfColumns; ++c) {
            [langGrid columnAtIndex:c].width = 134.0;
        }
        [srcRow addArrangedSubview:langGrid];
        appendCardRowView(lookupCard, srcRow, false);

        // Section 3: Pronunciation (TTS)
        NSStackView* ttsCard = beginSection(stack, trUtf8(lang, StrId::SetSecPronunciation));
        autoReadSw = addSwitchRow(ttsCard, trUtf8(lang, StrId::SetToggleAutoRead), "", draft.autoReadOnHover, false);

        NSSegmentedControl* accSeg = [NSSegmentedControl segmentedControlWithLabels:@[
            macui::nsFromUtf8(trUtf8(lang, StrId::SetAccentUs)),
            macui::nsFromUtf8(trUtf8(lang, StrId::SetAccentUk))
        ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onAccentChanged:)];
        accSeg.selectedSegment = (toLowerAscii(draft.ttsAccent) == "uk") ? 1 : 0;
        addControlRow(ttsCard, trUtf8(lang, StrId::SetLblVoiceAccent), "", accSeg, true);

        appendVoiceSelectorRow(ttsCard, false, nullptr, "", "", true);

        const AiProvider activeProv = draft.ai.effectiveProvider();
        std::string activeTtsLabel = trUtf8(lang, StrId::SetTtsEngineSystem);
        if ((activeProv == AiProvider::BuiltinLocal ||
             (activeProv == AiProvider::ExternalLocal && toLowerAscii(trimAscii(draft.ai.externalTtsMode)) == "builtin")) &&
            !draft.ai.activeTtsModelId.empty()) {
            for (const auto& tm : ttsModels) {
                if (tm.id == draft.ai.activeTtsModelId) {
                    activeTtsLabel = tm.displayName;
                    break;
                }
            }
        } else if (activeProv == AiProvider::ExternalLocal && toLowerAscii(trimAscii(draft.ai.externalTtsMode)) == "external") {
            const std::string extTtsMd = trimAscii(draft.ai.externalTtsModel);
            activeTtsLabel = extTtsMd.empty()
                ? std::string(trUtf8(lang, StrId::SetExtEngineApi))
                : (std::string(trUtf8(lang, StrId::SetExtEngineApi)) + " · " + extTtsMd);
        } else if (activeProv == AiProvider::CloudApi && toLowerAscii(draft.ttsProvider) == "cloud") {
            activeTtsLabel = trUtf8(lang, StrId::SetTtsEngineCloud);
        }
        addControlRow(ttsCard, trUtf8(lang, StrId::SetLblTtsEngine),
                      trFmtUtf8(lang, StrId::SetTtsManagedInAiHintFmt, activeTtsLabel), nil, true);
    }

    // -----------------------------------------------------------------------
    // Tab 2: AI Setup (Model Library opens as a popup under Built-in Local)
    // -----------------------------------------------------------------------
    void buildTabAiSetup(NSStackView* stack) {
        UiLang lang = currentLang();
        addPageHeader(stack, trUtf8(lang, StrId::SetHdrAiTitle), trUtf8(lang, StrId::SetHdrAiSub));

        const AiProvider prov = draft.ai.effectiveProvider();

        // Section 1: Mutually Exclusive 4-Provider Radio Card
        NSStackView* provCard = beginSection(stack, trUtf8(lang, StrId::SetSecAiProvider));
        struct ProvSpec {
            AiProvider p;
            StrId title;
            StrId sub;
            NSString* symbol;
            NSColor* tint;
        };
        const ProvSpec specs[4] = {
            { AiProvider::BuiltinLocal,  StrId::SetProvBuiltinTitle,  StrId::SetProvBuiltinSub,  @"cpu",         [NSColor systemIndigoColor] },
            { AiProvider::ExternalLocal, StrId::SetProvExternalTitle, StrId::SetProvExternalSub, @"server.rack", [NSColor systemBlueColor] },
            { AiProvider::CloudApi,      StrId::SetProvCloudTitle,    StrId::SetProvCloudSub,    @"cloud",       [NSColor systemPurpleColor] },
            { AiProvider::Off,           StrId::SetProvOffTitle,      StrId::SetProvOffSub,      @"book.closed", [NSColor systemGrayColor] },
        };
        for (int i = 0; i < 4; ++i) {
            const bool selected = (specs[i].p == prov);
            HoverDictRowClickView* rowWrap = [[HoverDictRowClickView alloc] init];
            rowWrap.target = delegate;
            rowWrap.action = @selector(onSelectProvider:);
            rowWrap.rowTag = static_cast<NSInteger>(specs[i].p);

            NSStackView* row = [[NSStackView alloc] init];
            row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            row.alignment = NSLayoutAttributeCenterY;
            row.spacing = 11.0;
            row.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);
            row.translatesAutoresizingMaskIntoConstraints = NO;

            NSButton* radio = [NSButton radioButtonWithTitle:@"" target:delegate action:@selector(onSelectProvider:)];
            radio.tag = static_cast<NSInteger>(specs[i].p);
            radio.state = selected ? NSControlStateValueOn : NSControlStateValueOff;
            [row addArrangedSubview:radio];

            [row addArrangedSubview:macui::makeSymbolBadge(specs[i].symbol, specs[i].tint, 26.0)];

            NSStackView* txtCol = [[NSStackView alloc] init];
            txtCol.orientation = NSUserInterfaceLayoutOrientationVertical;
            txtCol.alignment = NSLayoutAttributeLeading;
            txtCol.spacing = 2.0;
            [txtCol setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

            NSTextField* t = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, specs[i].title))];
            t.font = macui::uiFont(13.0, selected ? NSFontWeightSemibold : NSFontWeightRegular);
            t.textColor = [NSColor labelColor];
            [txtCol addArrangedSubview:t];

            NSTextField* s = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(trUtf8(lang, specs[i].sub))];
            s.font = macui::uiFont(11.5, NSFontWeightRegular);
            s.textColor = [NSColor secondaryLabelColor];
            [s setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [txtCol addArrangedSubview:s];
            [row addArrangedSubview:txtCol];

            [rowWrap addSubview:row];
            [NSLayoutConstraint activateConstraints:@[
                [row.topAnchor constraintEqualToAnchor:rowWrap.topAnchor],
                [row.bottomAnchor constraintEqualToAnchor:rowWrap.bottomAnchor],
                [row.leadingAnchor constraintEqualToAnchor:rowWrap.leadingAnchor],
                [row.trailingAnchor constraintEqualToAnchor:rowWrap.trailingAnchor],
            ]];
            appendCardRowView(provCard, rowWrap, i > 0);
        }

        // Section 2: Active Provider Configuration
        if (prov == AiProvider::BuiltinLocal) {
            NSStackView* cfgCard = beginSection(stack, trUtf8(lang, StrId::SetSecBuiltinCfg));

            visionModelPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
            [visionModelPop.widthAnchor constraintEqualToConstant:280.0].active = YES;
            if (visionModels.empty()) {
                [visionModelPop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetDropNoVlmTitle))];
                visionModelPop.enabled = NO;
            } else {
                std::string activeId = modelMgr ? modelMgr->matchActiveVisionId(draft, installedModels) : draft.ai.activeVisionModelId;
                int sel = 0;
                for (size_t i = 0; i < visionModels.size(); ++i) {
                    std::string item = visionModels[i].displayName + " (" + formatBytesHuman(visionModels[i].totalBytes) + ")";
                    [visionModelPop addItemWithTitle:macui::nsFromUtf8(item)];
                    if (visionModels[i].id == activeId) sel = static_cast<int>(i);
                }
                [visionModelPop selectItemAtIndex:sel];
                visionModelPop.target = delegate;
                visionModelPop.action = @selector(onVisionModelChanged:);
            }
            addControlRow(cfgCard, trUtf8(lang, StrId::SetLblVisionModel),
                          visionModels.empty() ? trUtf8(lang, StrId::SetDownloadFromLibHint) : "",
                          visionModelPop, false);

            transModelPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
            [transModelPop.widthAnchor constraintEqualToConstant:280.0].active = YES;
            [transModelPop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetSameAsVision))];
            std::string activeTr = modelMgr ? modelMgr->matchActiveTranslateId(draft, installedModels) : draft.ai.activeTranslateModelId;
            int selTr = 0;
            for (size_t i = 0; i < transModels.size(); ++i) {
                std::string item = transModels[i].displayName + " (" + formatBytesHuman(transModels[i].totalBytes) + ")";
                [transModelPop addItemWithTitle:macui::nsFromUtf8(item)];
                if (transModels[i].id == activeTr) selTr = static_cast<int>(i) + 1;
            }
            [transModelPop selectItemAtIndex:selTr];
            transModelPop.target = delegate;
            transModelPop.action = @selector(onTransModelChanged:);
            addControlRow(cfgCard, trUtf8(lang, StrId::SetLblTranslateModel), trUtf8(lang, StrId::SetSingleModelSub), transModelPop, true);

            speechModelPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
            [speechModelPop.widthAnchor constraintEqualToConstant:280.0].active = YES;
            if (speechModels.empty()) {
                [speechModelPop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetPickerNoSpeech))];
                speechModelPop.enabled = NO;
            } else {
                [speechModelPop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetPickerAutoSpeech))];
                int selSp = 0;
                for (size_t i = 0; i < speechModels.size(); ++i) {
                    std::string item = speechModels[i].displayName + " (" + formatBytesHuman(speechModels[i].totalBytes) + ")";
                    [speechModelPop addItemWithTitle:macui::nsFromUtf8(item)];
                    if (speechModels[i].id == draft.ai.activeSpeechModelId) selSp = static_cast<int>(i) + 1;
                }
                [speechModelPop selectItemAtIndex:selSp];
                speechModelPop.target = delegate;
                speechModelPop.action = @selector(onSpeechModelChanged:);
            }
            addControlRow(cfgCard, trUtf8(lang, StrId::SetLblSpeechPicker), "", speechModelPop, true);

            ttsModelPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
            [ttsModelPop.widthAnchor constraintEqualToConstant:280.0].active = YES;
            [ttsModelPop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetPickerSystemTts))];
            int selTts = 0;
            for (size_t i = 0; i < ttsModels.size(); ++i) {
                std::string item = ttsModels[i].displayName + " (" + formatBytesHuman(ttsModels[i].totalBytes) + ")";
                [ttsModelPop addItemWithTitle:macui::nsFromUtf8(item)];
                if (ttsModels[i].id == draft.ai.activeTtsModelId) selTts = static_cast<int>(i) + 1;
            }
            [ttsModelPop selectItemAtIndex:selTts];
            ttsModelPop.target = delegate;
            ttsModelPop.action = @selector(onTtsModelChanged:);
            addControlRow(cfgCard, trUtf8(lang, StrId::SetLblTtsPicker),
                          trUtf8(lang, StrId::SetPickerSystemTtsSub), ttsModelPop, true);

            appendVoiceSelectorRow(cfgCard, false, nullptr, "", "", true);

            // Model Library popup launcher row (directly under Built-in Local)
            std::string libSub;
            if (installedModels.empty()) {
                libSub = trUtf8(lang, StrId::SetModelLibRowSubEmpty);
            } else {
                uint64_t totalBytes = modelMgr ? modelMgr->totalManagedStorageBytes(installedModels) : 0;
                const char* unit = trUtf8(lang, installedModels.size() == 1 ? StrId::SetModelSingular : StrId::SetModelPlural);
                libSub = trFmtUtf8(lang, StrId::SetModelLibRowSubFmt,
                                   std::to_string(installedModels.size()) + " " + unit,
                                   formatBytesHuman(totalBytes));
            }
            NSButton* libBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnOpenModelLibrary))
                                                  target:delegate action:@selector(onOpenModelLibrary:)];
            if (installedModels.empty()) macui::stylePrimaryButton(libBtn);
            else macui::styleGlassButton(libBtn, true);
            addControlRow(cfgCard, trUtf8(lang, StrId::SetTabModelLibrary), libSub, libBtn, true);

            // Friendly automatic optimization readout + Test Connection (zero llama.cpp technical knobs!)
            NSStackView* hwRow = [[NSStackView alloc] init];
            hwRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            hwRow.alignment = NSLayoutAttributeCenterY;
            hwRow.spacing = 12.0;
            hwRow.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);

            hwSummaryLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
                wideToUtf8(settings_ui::formatAutoHwSummaryLocalized(lang, hwInv)))];
            hwSummaryLbl.font = macui::uiFont(11.5, NSFontWeightRegular);
            hwSummaryLbl.textColor = [NSColor secondaryLabelColor];
            [hwSummaryLbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [hwSummaryLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];

            NSButton* testBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnTestConn))
                                                   target:delegate action:@selector(onTestConnection:)];
            macui::styleGlassButton(testBtn, true);

            [hwRow addView:hwSummaryLbl inGravity:NSStackViewGravityLeading];
            [hwRow addView:testBtn inGravity:NSStackViewGravityTrailing];
            appendCardRowView(cfgCard, hwRow, true);
            appendAiTestStatusRow(cfgCard, 0.0);
            startHardwareProbe();
        } else if (prov == AiProvider::ExternalLocal) {
            NSStackView* cfgCard = beginSection(stack, trUtf8(lang, StrId::SetSecExternalCfg));

            NSStackView* bar = [[NSStackView alloc] init];
            bar.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            bar.alignment = NSLayoutAttributeCenterY;
            bar.spacing = 8.0;
            bar.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);

            NSButton* olBtn = [NSButton buttonWithTitle:@"Ollama (11434)" target:delegate action:@selector(onExternalPreset:)];
            olBtn.tag = 0; macui::styleGlassButton(olBtn, true);
            NSButton* lmBtn = [NSButton buttonWithTitle:@"LM Studio (1234)" target:delegate action:@selector(onExternalPreset:)];
            lmBtn.tag = 1; macui::styleGlassButton(lmBtn, true);
            NSButton* autoBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnAutoDetect))
                                                   target:delegate action:@selector(onAutoDetectExternal:)];
            macui::styleGlassButton(autoBtn, true);
            NSButton* testBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnTestConn))
                                                   target:delegate action:@selector(onTestConnection:)];
            macui::styleGlassButton(testBtn, true);
            [bar addView:olBtn inGravity:NSStackViewGravityLeading];
            [bar addView:lmBtn inGravity:NSStackViewGravityLeading];
            [bar addView:autoBtn inGravity:NSStackViewGravityTrailing];
            [bar addView:testBtn inGravity:NSStackViewGravityTrailing];
            appendCardRowView(cfgCard, macui::makeGlassContainer(8.0, bar), false);
            appendAiTestStatusRow(cfgCard, 4.0);

            extEndpointTf   = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblPrimaryEp), draft.ai.externalEndpoint, "http://127.0.0.1:11434/v1/chat/completions", false, true);
            extModelTf      = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblPrimaryModel), draft.ai.externalModel, "qwen3.5:4b", false, true);
            extTransEpTf    = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblSplitTransEp), draft.ai.externalTranslateEndpoint, trUtf8(lang, StrId::CueExtTransEp), false, true);
            extTransModelTf = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblSplitTransModel), draft.ai.externalTranslateModel, trUtf8(lang, StrId::CueExtTransModel), false, true);
            extKeyTf        = (NSSecureTextField*)addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblLocalApiKey), draft.ai.externalApiKey, trUtf8(lang, StrId::CueOptional), true, true);
            extVisionSw     = addSwitchRow(cfgCard, trUtf8(lang, StrId::DlgAdvToggleVision), "", draft.ai.externalVisionEnabled, true);

            // Live Caption Speech (ASR): Local Neural | External API
            const bool extAsrApi = (toLowerAscii(trimAscii(draft.ai.externalAsrMode)) == "external");
            NSSegmentedControl* extAsrSeg = [NSSegmentedControl segmentedControlWithLabels:@[
                macui::nsFromUtf8(trUtf8(lang, StrId::SetExtEngineBuiltin)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetExtEngineApi))
            ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onExtAsrModeChanged:)];
            extAsrSeg.selectedSegment = extAsrApi ? 1 : 0;
            addControlRow(cfgCard, trUtf8(lang, StrId::SetLblExtAsrEngine), "", extAsrSeg, true);

            if (!extAsrApi) {
                speechModelPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
                [speechModelPop.widthAnchor constraintEqualToConstant:280.0].active = YES;
                [speechModelPop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetPickerAutoSpeech))];
                int selSp = 0;
                for (size_t i = 0; i < speechModels.size(); ++i) {
                    std::string item = speechModels[i].displayName + " (" + formatBytesHuman(speechModels[i].totalBytes) + ")";
                    [speechModelPop addItemWithTitle:macui::nsFromUtf8(item)];
                    if (speechModels[i].id == draft.ai.activeSpeechModelId) selSp = static_cast<int>(i) + 1;
                }
                [speechModelPop selectItemAtIndex:selSp];
                speechModelPop.target = delegate;
                speechModelPop.action = @selector(onSpeechModelChanged:);
                addControlRow(cfgCard, trUtf8(lang, StrId::SetLblSpeechPicker), "", speechModelPop, true);
            } else {
                extAsrEndpointTf = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblExtAsrEp),
                                                        draft.ai.externalAsrEndpoint, trUtf8(lang, StrId::CueExtAsrEp), false, true);
                extAsrModelTf    = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblExtAsrModel),
                                                        draft.ai.externalAsrModel, trUtf8(lang, StrId::CueExtAsrModel), false, true);
            }

            // Pronunciation Voice (TTS): System | Local Neural | External API
            const std::string extTtsMode = toLowerAscii(trimAscii(draft.ai.externalTtsMode));
            const int extTtsIdx = (extTtsMode == "external") ? 2 : (extTtsMode == "builtin" ? 1 : 0);
            NSSegmentedControl* extTtsSeg = [NSSegmentedControl segmentedControlWithLabels:@[
                macui::nsFromUtf8(trUtf8(lang, StrId::SetTtsEngineSystem)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetExtEngineBuiltin)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetExtEngineApi))
            ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onExtTtsModeChanged:)];
            extTtsSeg.selectedSegment = extTtsIdx;
            addControlRow(cfgCard, trUtf8(lang, StrId::SetLblTtsEngine), "", extTtsSeg, true);

            if (extTtsIdx == 0) {
                appendVoiceSelectorRow(cfgCard, false, nullptr, "", "", true);
            } else if (extTtsIdx == 1) {
                ttsModelPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
                [ttsModelPop.widthAnchor constraintEqualToConstant:280.0].active = YES;
                [ttsModelPop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetPickerSystemTts))];
                int selTts = 0;
                for (size_t i = 0; i < ttsModels.size(); ++i) {
                    std::string item = ttsModels[i].displayName + " (" + formatBytesHuman(ttsModels[i].totalBytes) + ")";
                    [ttsModelPop addItemWithTitle:macui::nsFromUtf8(item)];
                    if (ttsModels[i].id == draft.ai.activeTtsModelId) selTts = static_cast<int>(i) + 1;
                }
                [ttsModelPop selectItemAtIndex:selTts];
                ttsModelPop.target = delegate;
                ttsModelPop.action = @selector(onTtsModelChanged:);
                addControlRow(cfgCard, trUtf8(lang, StrId::SetLblTtsPicker),
                              trUtf8(lang, StrId::SetPickerSystemTtsSub), ttsModelPop, true);
                appendVoiceSelectorRow(cfgCard, false, nullptr, "", "", true);
            } else if (extTtsIdx == 2) {
                extTtsEndpointTf = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblExtTtsEp),
                                                        draft.ai.externalTtsEndpoint, trUtf8(lang, StrId::CueExtTtsEp), false, true);
                extTtsModelTf    = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblTtsCloudModel),
                                                        draft.ai.externalTtsModel, trUtf8(lang, StrId::CueExtTtsModel), false, true);
                appendVoiceSelectorRow(cfgCard, true, &extTtsVoiceTf,
                                       draft.ai.externalTtsVoice, trUtf8(lang, StrId::CueExtTtsVoice), true);
            }

            if (!extAsrApi || extTtsIdx == 1) {
                std::string libSub;
                if (installedModels.empty()) {
                    libSub = trUtf8(lang, StrId::SetModelLibRowSubEmpty);
                } else {
                    uint64_t totalBytes = modelMgr ? modelMgr->totalManagedStorageBytes(installedModels) : 0;
                    const char* unit = trUtf8(lang, installedModels.size() == 1 ? StrId::SetModelSingular : StrId::SetModelPlural);
                    libSub = trFmtUtf8(lang, StrId::SetModelLibRowSubFmt,
                                       std::to_string(installedModels.size()) + " " + unit,
                                       formatBytesHuman(totalBytes));
                }
                NSButton* libBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnOpenModelLibrary))
                                                      target:delegate action:@selector(onOpenModelLibrary:)];
                macui::styleGlassButton(libBtn, true);
                addControlRow(cfgCard, trUtf8(lang, StrId::SetTabModelLibrary), libSub, libBtn, true);
            }
        } else if (prov == AiProvider::CloudApi) {
            NSStackView* cfgCard = beginSection(stack, trUtf8(lang, StrId::SetSecCloudCfg));
            const CloudApiMode cm = inferCloudApiMode(draft.ai);

            NSSegmentedControl* modeSeg = [NSSegmentedControl segmentedControlWithLabels:@[
                macui::nsFromUtf8(trUtf8(lang, StrId::SetCloudModeGemini)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetCloudModeBailian)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetCloudModeOpenAi)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetCloudModeCustom))
            ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onCloudModeChanged:)];
            modeSeg.selectedSegment = static_cast<NSInteger>(cm);
            addControlRow(cfgCard, trUtf8(lang, StrId::SetLblCloudService), "", modeSeg, false);

            auto appendCloudTtsRows = [&](NSStackView* targetCard, bool officialAuto) {
                const bool cloudTtsOn = (toLowerAscii(draft.ttsProvider) == "cloud");
                NSSegmentedControl* engSeg = [NSSegmentedControl segmentedControlWithLabels:@[
                    macui::nsFromUtf8(trUtf8(lang, StrId::SetTtsEngineSystem)),
                    macui::nsFromUtf8(trUtf8(lang, StrId::SetTtsEngineCloud))
                ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onTtsProviderChanged:)];
                engSeg.selectedSegment = cloudTtsOn ? 1 : 0;
                addControlRow(targetCard, trUtf8(lang, StrId::SetLblTtsEngine),
                              cloudTtsOn ? trUtf8(lang, StrId::SetTtsCloudHint) : "", engSeg, true);
                if (cloudTtsOn) {
                    if (!officialAuto) {
                        ttsCloudModelTf = addFullWidthInputRow(targetCard, trUtf8(lang, StrId::SetLblTtsCloudModel),
                                                               draft.ttsCloudModel, trUtf8(lang, StrId::CueTtsCloudModel), false, true);
                        appendVoiceSelectorRow(targetCard, true, &ttsCloudVoiceTf,
                                               draft.ttsCloudVoice, "Kore", true);
                    } else {
                        appendVoiceSelectorRow(targetCard, false, nullptr, "", "", true);
                    }
                } else {
                    appendVoiceSelectorRow(targetCard, false, nullptr, "", "", true);
                }
            };

            auto appendCloudTestRow = [&](NSStackView* targetCard) {
                NSStackView* testRow = [[NSStackView alloc] init];
                testRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                testRow.alignment = NSLayoutAttributeCenterY;
                testRow.spacing = 10.0;
                testRow.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);
                NSTextField* stopLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::SetCloudStopNote))];
                stopLbl.font = macui::uiFont(11.5, NSFontWeightRegular);
                stopLbl.textColor = [NSColor secondaryLabelColor];
                [stopLbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
                [stopLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
                NSButton* testBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnTestConn))
                                                       target:delegate action:@selector(onTestConnection:)];
                macui::styleGlassButton(testBtn, true);
                [testRow addView:stopLbl inGravity:NSStackViewGravityLeading];
                [testRow addView:testBtn inGravity:NSStackViewGravityTrailing];
                appendCardRowView(targetCard, testRow, true);
                appendAiTestStatusRow(targetCard, 0.0);
            };

            if (cm != CloudApiMode::Custom) {
                const bool isGem = (cm == CloudApiMode::GeminiOfficial);
                cloudKeyTf = (NSSecureTextField*)addFullWidthInputRow(
                    cfgCard,
                    trUtf8(lang, settings_ui::officialCloudKeyLabelId(cm)),
                    draft.ai.cloudApiKey, isGem ? "AIza..." : "sk-...", true, true);

                if (officialCloudModeHasTranslateOptions(cm)) {
                    const auto& gOpts = officialCloudTranslateOptions(cm);
                    const int gi = findOfficialCloudTranslateOptionIdx(draft, cm);
                    geminiTransModelPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
                    [geminiTransModelPop.widthAnchor constraintEqualToConstant:260.0].active = YES;
                    for (const auto& opt : gOpts) {
                        [geminiTransModelPop addItemWithTitle:macui::nsFromUtf8(opt.displayName)];
                    }
                    [geminiTransModelPop selectItemAtIndex:gi];
                    geminiTransModelPop.target = delegate;
                    geminiTransModelPop.action = @selector(onGeminiTransModelChanged:);
                    addControlRow(cfgCard, trUtf8(lang, StrId::SetLblGeminiTransModel),
                                  trUtf8(lang, settings_ui::cloudTranslateOptionSubId(cm, gi)),
                                  geminiTransModelPop, true);
                }

                NSStackView* infoRow = [[NSStackView alloc] init];
                infoRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                infoRow.alignment = NSLayoutAttributeCenterY;
                infoRow.spacing = 10.0;
                infoRow.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);
                [infoRow addArrangedSubview:macui::makeSymbolBadge(@"checkmark.seal.fill", [NSColor systemGreenColor], 24.0)];

                NSStackView* infoCol = [[NSStackView alloc] init];
                infoCol.orientation = NSUserInterfaceLayoutOrientationVertical;
                infoCol.alignment = NSLayoutAttributeLeading;
                infoCol.spacing = 2.0;
                [infoCol setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
                NSTextField* itTitle = [NSTextField labelWithString:macui::nsFromUtf8(
                    trUtf8(lang, settings_ui::officialCloudTitleId(cm)))];
                itTitle.font = macui::uiFont(12.5, NSFontWeightSemibold);
                itTitle.textColor = [NSColor labelColor];
                [infoCol addArrangedSubview:itTitle];
                NSTextField* itDesc = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
                    trUtf8(lang, settings_ui::officialCloudDescId(cm)))];
                itDesc.font = macui::uiFont(11.5, NSFontWeightRegular);
                itDesc.textColor = [NSColor secondaryLabelColor];
                [itDesc setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
                [infoCol addArrangedSubview:itDesc];
                [infoRow addArrangedSubview:infoCol];
                appendCardRowView(cfgCard, infoRow, true);

                cloudVisionSw = addSwitchRow(cfgCard, trUtf8(lang, StrId::DlgAdvToggleVision), "", draft.ai.cloudVisionEnabled, true);
                appendCloudTtsRows(cfgCard, true);
                appendCloudTestRow(cfgCard);
            } else {
                NSStackView* bar = [[NSStackView alloc] init];
                bar.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                bar.alignment = NSLayoutAttributeCenterY;
                bar.spacing = 6.0;
                bar.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);
                const auto& presets = settings_ui::cloudPresets();
                for (size_t i = 0; i < presets.size(); ++i) {
                    NSButton* b = [NSButton buttonWithTitle:macui::nsFromUtf8(wideToUtf8(presets[i].label))
                                                     target:delegate action:@selector(onCloudPreset:)];
                    b.tag = static_cast<NSInteger>(i);
                    macui::styleGlassButton(b, true);
                    [bar addView:b inGravity:NSStackViewGravityLeading];
                }
                appendCardRowView(cfgCard, macui::makeGlassContainer(6.0, bar), true);

                cloudEndpointTf = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblCloudEp), draft.ai.cloudEndpoint, "https://api.openai.com/v1/chat/completions", false, true);
                cloudModelTf    = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblModelName), draft.ai.cloudModel, "gpt-4o-mini", false, true);
                cloudKeyTf      = (NSSecureTextField*)addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblApiKey), draft.ai.cloudApiKey, "sk-...", true, true);
                cloudVisionSw   = addSwitchRow(cfgCard, trUtf8(lang, StrId::DlgAdvToggleVision), "", draft.ai.cloudVisionEnabled, true);
                cloudFastSw     = addSwitchRow(cfgCard, trUtf8(lang, StrId::SetToggleCloudFastTitle), trUtf8(lang, StrId::SetToggleCloudFastSub), draft.ai.cloudFastPipeline, true);
                if (draft.ai.cloudFastPipeline) {
                    cloudTransModelTf    = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblCloudTransModel), draft.ai.cloudTranslateModel, trUtf8(lang, StrId::CueCloudTransModel), false, true);
                    cloudDecisionModelTf = addFullWidthInputRow(cfgCard, trUtf8(lang, StrId::SetLblCloudDecisionModel), draft.ai.cloudDecisionModel, trUtf8(lang, StrId::CueCloudDecisionModel), false, true);
                }
                appendCloudTtsRows(cfgCard, false);
                appendCloudTestRow(cfgCard);
            }
        } else {
            NSStackView* offCard = beginSection(stack, trUtf8(lang, StrId::SetSecOfflineMode));
            NSStackView* row = [[NSStackView alloc] init];
            row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            row.alignment = NSLayoutAttributeCenterY;
            row.spacing = 12.0;
            row.edgeInsets = NSEdgeInsetsMake(12, 14, 12, 14);
            [row addArrangedSubview:macui::makeSymbolBadge(@"checkmark.shield.fill", [NSColor systemGreenColor], 26.0)];
            NSTextField* offLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::SetOfflineModeDesc))];
            offLbl.font = macui::uiFont(12.5, NSFontWeightRegular);
            offLbl.textColor = [NSColor secondaryLabelColor];
            [offLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [row addArrangedSubview:offLbl];
            appendCardRowView(offCard, row, false);
        }
    }

    // -----------------------------------------------------------------------
    // Tab 3: Offline Dictionaries
    // -----------------------------------------------------------------------
    void buildTabDictionaries(NSStackView* stack) {
        UiLang lang = currentLang();

        NSButton* browseHdrBtn = nil;
        if (dictDl) {
            browseHdrBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnBrowseDicts))
                                              target:delegate action:@selector(onOpenDictCatalog:)];
            macui::stylePrimaryButton(browseHdrBtn);
        }
        addPageHeader(stack, trUtf8(lang, StrId::SetHdrDictTitle), trUtf8(lang, StrId::SetHdrDictSub), browseHdrBtn);

        // Unified Priority Ordered Dictionary List (manages macOS built-in dictionaries & offline files together)
        NSStackView* prioCard = beginSection(stack, trUtf8(lang, StrId::SetSecDictPriority));
        NSSegmentedControl* matchSeg = [NSSegmentedControl segmentedControlWithLabels:@[
            macui::nsFromUtf8(trUtf8(lang, StrId::SetDictMatchFirst)),
            macui::nsFromUtf8(trUtf8(lang, StrId::SetDictMatchAll))
        ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onDictMatchModeChanged:)];
        matchSeg.selectedSegment = (toLowerAscii(trimAscii(draft.dictMatchMode)) == "first") ? 0 : 1;
        addControlRow(prioCard, trUtf8(lang, StrId::SetLblDictMatchMode), "", matchSeg, false);

        const auto effList = effectiveDictPriorityList();
        const auto& baseCatalog = dictFullCatalog.empty() ? getOfficialDictCatalog() : dictFullCatalog;
        if (effList.empty()) {
            NSStackView* emptyRow = [[NSStackView alloc] init];
            emptyRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            emptyRow.alignment = NSLayoutAttributeCenterY;
            emptyRow.spacing = 10.0;
            emptyRow.edgeInsets = NSEdgeInsetsMake(14, 14, 14, 14);
            [emptyRow addArrangedSubview:macui::makeSymbolBadge(@"books.vertical", [NSColor secondaryLabelColor], 26.0)];
            NSTextField* emptyLbl = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::SetNoDictsConfigured))];
            emptyLbl.font = macui::uiFont(12.5, NSFontWeightRegular);
            emptyLbl.textColor = [NSColor secondaryLabelColor];
            [emptyRow addArrangedSubview:emptyLbl];
            appendCardRowView(prioCard, emptyRow, true);
        } else {
            for (size_t i = 0; i < effList.size(); ++i) {
                const std::string& d = effList[i];
                const bool isSys = isMacSystemDictToken(d);
                std::string dispName;
                std::string sub;
                if (isSys) {
                    const SystemDictInfo* info = findInstalledSysDictByToken(d);
                    if (info) {
                        dispName = info->displayName;
                        sub = trUtf8(lang, StrId::SetMacSystemDictLabel);
                        if (!info->shortName.empty() && info->shortName != info->displayName) {
                            sub += " \xC2\xB7 " + info->shortName;
                        }
                    } else {
                        const std::string specId = extractMacSystemDictId(d);
                        dispName = specId.empty() ? std::string(trUtf8(lang, StrId::SetMacSystemDictLabel)) : specId;
                        sub = trUtf8(lang, StrId::SetMacSystemDictLabel);
                    }
                } else {
                    dispName = basenameFromPath(d);
                    std::string normD = toLowerAscii(d);
                    std::replace(normD.begin(), normD.end(), '\\', '/');
                    for (const auto& sp : baseCatalog) {
                        std::string hintLow = toLowerAscii(sp.installedHintRelPath);
                        if (!hintLow.empty() && normD.find(hintLow) != std::string::npos) {
                            // Keep ECDICT Compact vs Full distinct if size known
                            if (sp.id == "ecdict-full") {
                                auto szIt = cachedLocalDictSizes.find(d);
                                if (szIt == cachedLocalDictSizes.end() || szIt->second < 45000000ULL) continue;
                            }
                            dispName = sp.displayName;
                            break;
                        }
                    }
                    sub = d;
                    auto szIt = cachedLocalDictSizes.find(d);
                    if (szIt != cachedLocalDictSizes.end() && szIt->second > 0) {
                        sub += " \xC2\xB7 " + formatBytesHuman(szIt->second);
                    }
                }
                std::string title = "#" + std::to_string(i + 1) + "  " + dispName;

                NSStackView* acts = [[NSStackView alloc] init];
                acts.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                acts.spacing = 6.0;

                NSButton* upBtn = [NSButton buttonWithImage:macui::symbolImage(@"chevron.up", nil, 11.5)
                                                     target:delegate action:@selector(onMoveDictUpAtRow:)];
                upBtn.tag = static_cast<NSInteger>(i);
                upBtn.enabled = (i > 0);
                upBtn.toolTip = macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnMoveUp));
                macui::styleGlassButton(upBtn, true);

                NSButton* dnBtn = [NSButton buttonWithImage:macui::symbolImage(@"chevron.down", nil, 11.5)
                                                     target:delegate action:@selector(onMoveDictDownAtRow:)];
                dnBtn.tag = static_cast<NSInteger>(i);
                dnBtn.enabled = (i + 1 < effList.size());
                dnBtn.toolTip = macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnMoveDown));
                macui::styleGlassButton(dnBtn, true);

                NSButton* rmBtn = [NSButton buttonWithImage:macui::symbolImage(@"trash", nil, 11.5)
                                                     target:delegate action:@selector(onRemoveDictAtRow:)];
                rmBtn.tag = static_cast<NSInteger>(i);
                rmBtn.toolTip = macui::nsFromUtf8(trUtf8(lang, StrId::Remove));
                rmBtn.contentTintColor = [NSColor systemRedColor];
                macui::styleGlassButton(rmBtn, true);

                [acts addArrangedSubview:upBtn];
                [acts addArrangedSubview:dnBtn];
                [acts addArrangedSubview:rmBtn];
                addControlRow(prioCard, title, sub, macui::makeGlassContainer(4.0, acts), true);
            }
        }

        // Action Toolbar Row: Include macOS Dictionary... + Add Local File...
        NSStackView* addRowBar = [[NSStackView alloc] init];
        addRowBar.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        addRowBar.alignment = NSLayoutAttributeCenterY;
        addRowBar.spacing = 10.0;
        addRowBar.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);

        NSButton* incMacBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetMacBtnIncludeSysDict))
                                                 target:delegate action:@selector(onOpenSysDictPicker:)];
        macui::styleGlassButton(incMacBtn, true);
        [addRowBar addView:incMacBtn inGravity:NSStackViewGravityLeading];

        NSButton* addBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetMacAddDictFile))
                                              target:delegate action:@selector(onAddDictFile:)];
        macui::styleGlassButton(addBtn, true);
        [addRowBar addView:addBtn inGravity:NSStackViewGravityLeading];

        if (dictDl) {
            NSButton* dlMoreBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnBrowseDicts))
                                                     target:delegate action:@selector(onOpenDictCatalog:)];
            macui::styleGlassButton(dlMoreBtn, true);
            [addRowBar addView:dlMoreBtn inGravity:NSStackViewGravityTrailing];
        }
        appendCardRowView(prioCard, addRowBar, true);

        // Live background download progress card when an active download is running
        DictDownloadSnapshot dictSnap = dictDl ? dictDl->downloadState() : DictDownloadSnapshot{};
        if (dictSnap.active) {
            NSStackView* dlCard = beginSection(stack, trUtf8(lang, StrId::SetSecDictDownload));
            NSStackView* dlCol = [[NSStackView alloc] init];
            dlCol.orientation = NSUserInterfaceLayoutOrientationVertical;
            dlCol.alignment = NSLayoutAttributeLeading;
            dlCol.spacing = 8.0;
            dlCol.edgeInsets = NSEdgeInsetsMake(10, 14, 12, 14);

            NSStackView* topLine = [[NSStackView alloc] init];
            topLine.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            topLine.alignment = NSLayoutAttributeCenterY;
            topLine.spacing = 10.0;

            int pct = dictSnap.totalBytes > 0
                ? static_cast<int>((dictSnap.downloadedBytes * 100ULL) / dictSnap.totalBytes) : 0;
            std::string st = dictSnap.displayName + " \xC2\xB7 " +
                             localizeDictStageUtf8(lang, dictSnap.stageText) + " " + std::to_string(pct) + "%";
            std::string spd = formatBytesPerSecUtf8(dictSnap.bytesPerSec);
            if (!spd.empty()) st += " \xC2\xB7 " + spd;

            dictDlStatusLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(st)];
            dictDlStatusLbl.font = macui::uiFont(12.5, NSFontWeightMedium);
            dictDlStatusLbl.textColor = [NSColor controlAccentColor];
            [dictDlStatusLbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [dictDlStatusLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];

            NSButton* cancelBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::Cancel))
                                                     target:delegate action:@selector(onCancelDictDownload:)];
            macui::styleGlassButton(cancelBtn, true);
            cancelBtn.contentTintColor = [NSColor systemRedColor];

            [topLine addView:dictDlStatusLbl inGravity:NSStackViewGravityLeading];
            [topLine addView:cancelBtn inGravity:NSStackViewGravityTrailing];
            topLine.translatesAutoresizingMaskIntoConstraints = NO;
            [dlCol addArrangedSubview:topLine];
            [topLine.leadingAnchor constraintEqualToAnchor:dlCol.leadingAnchor constant:14.0].active = YES;
            [topLine.trailingAnchor constraintEqualToAnchor:dlCol.trailingAnchor constant:-14.0].active = YES;

            dictTabProgressBar = [[NSProgressIndicator alloc] init];
            dictTabProgressBar.style = NSProgressIndicatorStyleBar;
            dictTabProgressBar.minValue = 0.0;
            dictTabProgressBar.maxValue = 100.0;
            dictTabProgressBar.indeterminate = (dictSnap.totalBytes == 0);
            dictTabProgressBar.doubleValue = std::clamp<double>(pct, 0.0, 100.0);
            if (dictTabProgressBar.indeterminate) [dictTabProgressBar startAnimation:nil];
            dictTabProgressBar.translatesAutoresizingMaskIntoConstraints = NO;
            [dlCol addArrangedSubview:dictTabProgressBar];
            [dictTabProgressBar.leadingAnchor constraintEqualToAnchor:dlCol.leadingAnchor constant:14.0].active = YES;
            [dictTabProgressBar.trailingAnchor constraintEqualToAnchor:dlCol.trailingAnchor constant:-14.0].active = YES;
            appendCardRowView(dlCard, dlCol, false);
        } else if (!dictCatalogNotice.empty()) {
            dictDlStatusLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(dictCatalogNotice)];
            dictDlStatusLbl.font = macui::uiFont(12.0, NSFontWeightMedium);
            dictDlStatusLbl.textColor = [NSColor secondaryLabelColor];
            pinFullWidth(stack, dictDlStatusLbl);
        }
    }

    // -----------------------------------------------------------------------
    // Tab 4: About & Updates
    // -----------------------------------------------------------------------
    std::string formatMacUpdateStatus(UiLang lang, const UpdateSnapshot& s) const {
        switch (s.phase) {
            case UpdatePhase::Checking:
                return trUtf8(lang, StrId::SetAboutStatusChecking);
            case UpdatePhase::UpToDate:
                return trFmtUtf8(lang, StrId::SetAboutStatusUpToDateFmt, s.installedVersion);
            case UpdatePhase::UpdateAvailable:
                if (s.canSelfUpdate && s.updatePkg.valid()) {
                    std::string sz = s.updatePkg.sizeBytes > 0
                        ? formatBytesHuman(s.updatePkg.sizeBytes) : "minimal";
                    return trFmtUtf8(lang, StrId::SetAboutStatusAvailableFmt, s.latestVersion, sz);
                }
                return trFmtUtf8(lang, StrId::SetAboutStatusAvailableFullFmt, s.latestVersion);
            case UpdatePhase::Downloading: {
                int pct = (s.totalBytes > 0)
                    ? static_cast<int>((s.downloadedBytes * 100ULL) / s.totalBytes) : 0;
                return trFmtUtf8(lang, StrId::SetAboutStatusDownloadingFmt, s.latestVersion, std::to_string(pct));
            }
            case UpdatePhase::Verifying:
                return trUtf8(lang, StrId::SetAboutStatusVerifying);
            case UpdatePhase::Extracting:
                return trUtf8(lang, StrId::SetAboutStatusExtracting);
            case UpdatePhase::ReadyToInstall:
                return trFmtUtf8(lang, StrId::SetAboutStatusReadyFmt, s.latestVersion);
            case UpdatePhase::Error:
                return trFmtUtf8(lang, StrId::SetAboutStatusErrorFmt, s.error);
            case UpdatePhase::Idle:
            default:
                return trUtf8(lang, StrId::SetAboutStatusIdle);
        }
    }

    void rebindUpdateObserver() {
        if (!updateMgr) return;
        auto token = aliveToken;
        Impl* self = this;
        updateMgr->setObserver([self, token](const UpdateSnapshot& snap) {
            UpdateSnapshot copy = snap;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire)) return;
                bool structuralChange = (self->updateSnap.phase != copy.phase ||
                                         self->updateSnap.latestVersion != copy.latestVersion ||
                                         self->updateSnap.updateAvailable != copy.updateAvailable ||
                                         self->updateSnap.changelogs.size() != copy.changelogs.size());
                self->updateSnap = copy;
                if (structuralChange) {
                    self->tabDirty[4] = true;
                    if (self->sidebarTable) self->refreshChromeLocalization(true);
                    if (self->open && self->activeTab == 4) self->presentActiveTab(false, false);
                } else if (self->activeTab == 4) {
                    UiLang lang = self->currentLang();
                    if (self->aboutStatusLbl) {
                        self->aboutStatusLbl.stringValue = macui::nsFromUtf8(self->formatMacUpdateStatus(lang, self->updateSnap));
                    }
                    if (self->aboutProgressBar && self->updateSnap.totalBytes > 0) {
                        double pct = (100.0 * static_cast<double>(self->updateSnap.downloadedBytes)) /
                                     static_cast<double>(self->updateSnap.totalBytes);
                        self->aboutProgressBar.indeterminate = NO;
                        self->aboutProgressBar.doubleValue = std::clamp(pct, 0.0, 100.0);
                    }
                }
            });
        });
    }

    void buildTabAbout(NSStackView* stack) {
        UiLang lang = currentLang();
        const auto& vinfo = appVersionInfo();
        addPageHeader(stack, trUtf8(lang, StrId::SetHdrAboutTitle), trUtf8(lang, StrId::SetHdrAboutSub));

        // Section 1: Version & Updates
        NSStackView* verCard = beginSection(stack, trUtf8(lang, StrId::SetSecAboutVersion));

        // Hero row: App Icon + HoverDict vX.Y.Z + Build metadata
        NSStackView* heroRow = [[NSStackView alloc] init];
        heroRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        heroRow.alignment = NSLayoutAttributeCenterY;
        heroRow.spacing = 12.0;
        heroRow.edgeInsets = NSEdgeInsetsMake(12, 14, 12, 14);

        NSImageView* iconView = [[NSImageView alloc] initWithFrame:NSMakeRect(0, 0, 40, 40)];
        iconView.image = [NSApp applicationIconImage];
        iconView.translatesAutoresizingMaskIntoConstraints = NO;
        [NSLayoutConstraint activateConstraints:@[
            [iconView.widthAnchor constraintEqualToConstant:40.0],
            [iconView.heightAnchor constraintEqualToConstant:40.0],
        ]];
        [heroRow addArrangedSubview:iconView];

        NSStackView* metaCol = [[NSStackView alloc] init];
        metaCol.orientation = NSUserInterfaceLayoutOrientationVertical;
        metaCol.alignment = NSLayoutAttributeLeading;
        metaCol.spacing = 3.0;
        [metaCol setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

        std::string titleText = "HoverDict  v" + vinfo.version;
        if (updateSnap.updateAvailable && !updateSnap.latestVersion.empty()) {
            titleText += "  \xE2\x86\x92  v" + updateSnap.latestVersion;
        }
        NSTextField* nameLbl = [NSTextField labelWithString:macui::nsFromUtf8(titleText)];
        nameLbl.font = macui::uiFont(15.0, NSFontWeightSemibold);
        nameLbl.textColor = [NSColor labelColor];
        [metaCol addArrangedSubview:nameLbl];

        std::string metaText = trFmtUtf8(lang, StrId::SetAboutBuildMetaFmt,
                                         vinfo.version, vinfo.gitCommit, platformDisplayName(vinfo.platformId));
        NSTextField* metaLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(metaText)];
        metaLbl.font = macui::uiFont(11.5, NSFontWeightRegular);
        metaLbl.textColor = [NSColor secondaryLabelColor];
        [metaCol addArrangedSubview:metaLbl];

        [heroRow addArrangedSubview:metaCol];
        appendCardRowView(verCard, heroRow, false);

        // Status + optional progress row
        NSStackView* stCol = [[NSStackView alloc] init];
        stCol.orientation = NSUserInterfaceLayoutOrientationVertical;
        stCol.alignment = NSLayoutAttributeLeading;
        stCol.spacing = 8.0;
        stCol.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);

        aboutStatusLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(formatMacUpdateStatus(lang, updateSnap))];
        aboutStatusLbl.font = macui::uiFont(12.5, NSFontWeightMedium);
        if (updateSnap.phase == UpdatePhase::UpToDate || updateSnap.phase == UpdatePhase::ReadyToInstall) {
            aboutStatusLbl.textColor = [NSColor systemGreenColor];
        } else if (updateSnap.phase == UpdatePhase::Error) {
            aboutStatusLbl.textColor = [NSColor systemOrangeColor];
        } else if (updateSnap.phase == UpdatePhase::UpdateAvailable || updateSnap.phase == UpdatePhase::Checking ||
                   updateSnap.phase == UpdatePhase::Downloading || updateSnap.phase == UpdatePhase::Verifying ||
                   updateSnap.phase == UpdatePhase::Extracting) {
            aboutStatusLbl.textColor = [NSColor controlAccentColor];
        } else {
            aboutStatusLbl.textColor = [NSColor secondaryLabelColor];
        }
        [aboutStatusLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [stCol addArrangedSubview:aboutStatusLbl];

        const bool isWorkingTransfer =
            (updateSnap.phase == UpdatePhase::Downloading ||
             updateSnap.phase == UpdatePhase::Verifying ||
             updateSnap.phase == UpdatePhase::Extracting);
        if (isWorkingTransfer) {
            aboutProgressBar = [[NSProgressIndicator alloc] init];
            aboutProgressBar.style = NSProgressIndicatorStyleBar;
            aboutProgressBar.minValue = 0.0;
            aboutProgressBar.maxValue = 100.0;
            if (updateSnap.phase == UpdatePhase::Downloading && updateSnap.totalBytes > 0) {
                aboutProgressBar.indeterminate = NO;
                aboutProgressBar.doubleValue = std::clamp(
                    (100.0 * static_cast<double>(updateSnap.downloadedBytes)) / static_cast<double>(updateSnap.totalBytes),
                    0.0, 100.0);
            } else {
                aboutProgressBar.indeterminate = YES;
                [aboutProgressBar startAnimation:nil];
            }
            aboutProgressBar.translatesAutoresizingMaskIntoConstraints = NO;
            [stCol addArrangedSubview:aboutProgressBar];
            [aboutProgressBar.leadingAnchor constraintEqualToAnchor:stCol.leadingAnchor constant:14.0].active = YES;
            [aboutProgressBar.trailingAnchor constraintEqualToAnchor:stCol.trailingAnchor constant:-14.0].active = YES;
        }
        appendCardRowView(verCard, stCol, true);

        // Action buttons row
        NSStackView* btnRow = [[NSStackView alloc] init];
        btnRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        btnRow.alignment = NSLayoutAttributeCenterY;
        btnRow.spacing = 10.0;
        btnRow.edgeInsets = NSEdgeInsetsMake(10, 14, 12, 14);

        if (isWorkingTransfer) {
            if (updateSnap.phase == UpdatePhase::Downloading) {
                NSButton* cancelBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::Cancel))
                                                         target:delegate action:@selector(onCancelUpdate:)];
                macui::styleGlassButton(cancelBtn, true);
                cancelBtn.contentTintColor = [NSColor systemRedColor];
                [btnRow addArrangedSubview:cancelBtn];
            }
        } else if (updateSnap.phase == UpdatePhase::ReadyToInstall) {
            NSButton* restartBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetAboutBtnRestartApply))
                                                      target:delegate action:@selector(onRestartApplyUpdate:)];
            macui::stylePrimaryButton(restartBtn);
            [btnRow addArrangedSubview:restartBtn];
        } else if (updateSnap.phase == UpdatePhase::UpdateAvailable && updateSnap.canSelfUpdate && updateSnap.updatePkg.valid()) {
            std::string updLbl = (updateSnap.updatePkg.sizeBytes > 0)
                ? trFmtUtf8(lang, StrId::SetAboutBtnDownloadUpdateFmt,
                            updateSnap.latestVersion, formatBytesHuman(updateSnap.updatePkg.sizeBytes))
                : std::string(trUtf8(lang, StrId::SetAboutBtnDownloadUpdate));
            NSButton* updBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(updLbl)
                                                  target:delegate action:@selector(onDownloadUpdate:)];
            macui::stylePrimaryButton(updBtn);
            [btnRow addArrangedSubview:updBtn];
        } else {
            NSButton* chkBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetAboutBtnCheckUpdates))
                                                  target:delegate action:@selector(onCheckUpdates:)];
            macui::stylePrimaryButton(chkBtn);
            chkBtn.enabled = !updateSnap.busy;
            [btnRow addArrangedSubview:chkBtn];
        }

        NSButton* relBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetAboutBtnReleasesPage))
                                              target:delegate action:@selector(onOpenReleasesPage:)];
        macui::styleGlassButton(relBtn, true);
        [btnRow addArrangedSubview:relBtn];

        appendCardRowView(verCard, btnRow, true);

        autoCheckUpdatesSw = addSwitchRow(verCard,
            trUtf8(lang, StrId::SetToggleAutoCheckUpdatesTitle),
            trUtf8(lang, StrId::SetToggleAutoCheckUpdatesSub),
            draft.autoCheckUpdates, true);

        // Section 2: Localized Changelog ("What's New")
        NSStackView* logCard = beginSection(stack, trUtf8(lang, StrId::SetSecAboutChangelog));
        NSStackView* logRow = [[NSStackView alloc] init];
        logRow.orientation = NSUserInterfaceLayoutOrientationVertical;
        logRow.alignment = NSLayoutAttributeLeading;
        logRow.edgeInsets = NSEdgeInsetsMake(12, 14, 14, 14);

        std::string notesUtf8 = formatLocalizedChangelogUtf8(updateSnap.changelogs, lang);
        if (notesUtf8.empty()) notesUtf8 = trUtf8(lang, StrId::SetAboutChangelogEmpty);
        NSTextField* logLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(notesUtf8)];
        logLbl.font = macui::uiFont(12.5, NSFontWeightRegular);
        logLbl.textColor = updateSnap.changelogs.empty() ? [NSColor secondaryLabelColor] : [NSColor labelColor];
        logLbl.selectable = YES;
        [logLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [logRow addArrangedSubview:logLbl];
        appendCardRowView(logCard, logRow, false);
    }

    // -----------------------------------------------------------------------
    // Model Library Popup Window (within AI Setup -> Built-in Local)
    // -----------------------------------------------------------------------
    void ensureModelLibraryWindow() {
        if (modelLibWindow) return;

        modelLibWindow = [[HoverDictStandardWindow alloc] initWithContentRect:NSMakeRect(0, 0, 740, 590)
                                                                    styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                                               NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView)
                                                                      backing:NSBackingStoreBuffered
                                                                        defer:NO];
        modelLibWindow.titlebarAppearsTransparent = YES;
        modelLibWindow.titleVisibility = NSWindowTitleHidden;
        modelLibWindow.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
        modelLibWindow.minSize = NSMakeSize(620, 460);
        modelLibWindow.delegate = delegate;
        modelLibWindow.releasedWhenClosed = NO;

        macui::installWindowBackdrop(modelLibWindow, NSVisualEffectMaterialUnderWindowBackground);
        NSView* root = modelLibWindow.contentView;

        // Top header + segmented navigation
        NSStackView* topBar = [[NSStackView alloc] init];
        topBar.orientation = NSUserInterfaceLayoutOrientationVertical;
        topBar.alignment = NSLayoutAttributeLeading;
        topBar.spacing = 12.0;
        topBar.edgeInsets = NSEdgeInsetsMake(34, 24, 14, 24);
        topBar.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:topBar];

        NSStackView* hdrRow = [[NSStackView alloc] init];
        hdrRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        hdrRow.alignment = NSLayoutAttributeCenterY;
        hdrRow.spacing = 12.0;

        NSStackView* titles = [[NSStackView alloc] init];
        titles.orientation = NSUserInterfaceLayoutOrientationVertical;
        titles.alignment = NSLayoutAttributeLeading;
        titles.spacing = 2.0;
        [titles setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

        modelLibTitleLbl = [NSTextField labelWithString:@""];
        modelLibTitleLbl.font = macui::uiFont(18.0, NSFontWeightBold);
        modelLibTitleLbl.textColor = [NSColor labelColor];
        [titles addArrangedSubview:modelLibTitleLbl];

        modelLibStorageLbl = [NSTextField labelWithString:@""];
        modelLibStorageLbl.font = macui::uiFont(12.0, NSFontWeightRegular);
        modelLibStorageLbl.textColor = [NSColor secondaryLabelColor];
        [titles addArrangedSubview:modelLibStorageLbl];

        NSStackView* hdrActs = [[NSStackView alloc] init];
        hdrActs.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        hdrActs.spacing = 8.0;

        modelLibAddBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onAddLocalGguf:)];
        macui::styleGlassButton(modelLibAddBtn, true);
        modelLibFolderBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onOpenModelsFolder:)];
        macui::styleGlassButton(modelLibFolderBtn, true);
        [hdrActs addArrangedSubview:modelLibAddBtn];
        [hdrActs addArrangedSubview:modelLibFolderBtn];

        [hdrRow addView:titles inGravity:NSStackViewGravityLeading];
        [hdrRow addView:macui::makeGlassContainer(8.0, hdrActs) inGravity:NSStackViewGravityTrailing];
        pinFullWidth(topBar, hdrRow);

        NSStackView* navRow = [[NSStackView alloc] init];
        navRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        navRow.alignment = NSLayoutAttributeCenterY;
        navRow.spacing = 12.0;

        modelLibSubSeg = [NSSegmentedControl segmentedControlWithLabels:@[ @"", @"", @"" ]
                                                           trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                 target:delegate
                                                                 action:@selector(onLibSubtab:)];
        modelLibSubSeg.controlSize = NSControlSizeRegular;

        modelLibMirrorLbl = [NSTextField labelWithString:@""];
        modelLibMirrorLbl.font = macui::uiFont(11.5, NSFontWeightRegular);
        modelLibMirrorLbl.textColor = [NSColor secondaryLabelColor];

        modelLibMirrorSeg = [NSSegmentedControl segmentedControlWithLabels:@[ @"Hugging Face", @"hf-mirror.com" ]
                                                              trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                    target:delegate
                                                                    action:@selector(onHfMirrorChanged:)];
        modelLibMirrorSeg.controlSize = NSControlSizeSmall;

        [navRow addView:modelLibSubSeg inGravity:NSStackViewGravityLeading];
        [navRow addView:modelLibMirrorLbl inGravity:NSStackViewGravityTrailing];
        [navRow addView:modelLibMirrorSeg inGravity:NSStackViewGravityTrailing];
        pinFullWidth(topBar, navRow);

        NSBox* topSep = macui::makeHairlineSeparator();
        [root addSubview:topSep];

        modelLibScroll = [[NSScrollView alloc] init];
        modelLibScroll.hasVerticalScroller = YES;
        modelLibScroll.hasHorizontalScroller = NO;
        modelLibScroll.drawsBackground = NO;
        modelLibScroll.autohidesScrollers = YES;
        modelLibScroll.borderType = NSNoBorder;
        modelLibScroll.automaticallyAdjustsContentInsets = NO;
        modelLibScroll.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:modelLibScroll];

        NSBox* botSep = macui::makeHairlineSeparator();
        [root addSubview:botSep];

        NSView* footer = [[NSView alloc] init];
        footer.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:footer];

        modelLibStatusLbl = [NSTextField labelWithString:@""];
        modelLibStatusLbl.font = macui::uiFont(12.0, NSFontWeightRegular);
        modelLibStatusLbl.textColor = [NSColor secondaryLabelColor];
        modelLibStatusLbl.lineBreakMode = NSLineBreakByTruncatingTail;
        modelLibStatusLbl.translatesAutoresizingMaskIntoConstraints = NO;
        [modelLibStatusLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [footer addSubview:modelLibStatusLbl];

        modelLibDoneBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onCloseModelLibrary:)];
        macui::stylePrimaryButton(modelLibDoneBtn);
        modelLibDoneBtn.controlSize = NSControlSizeLarge;
        modelLibDoneBtn.keyEquivalent = @"\x1b";
        modelLibDoneBtn.translatesAutoresizingMaskIntoConstraints = NO;
        [footer addSubview:modelLibDoneBtn];

        [NSLayoutConstraint activateConstraints:@[
            [topBar.topAnchor constraintEqualToAnchor:root.topAnchor],
            [topBar.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [topBar.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],

            [topSep.topAnchor constraintEqualToAnchor:topBar.bottomAnchor],
            [topSep.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20.0],
            [topSep.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20.0],

            [modelLibScroll.topAnchor constraintEqualToAnchor:topSep.bottomAnchor],
            [modelLibScroll.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [modelLibScroll.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [modelLibScroll.bottomAnchor constraintEqualToAnchor:botSep.topAnchor],

            [botSep.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20.0],
            [botSep.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20.0],
            [botSep.bottomAnchor constraintEqualToAnchor:footer.topAnchor],

            [footer.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [footer.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [footer.bottomAnchor constraintEqualToAnchor:root.bottomAnchor],
            [footer.heightAnchor constraintEqualToConstant:54.0],

            [modelLibStatusLbl.centerYAnchor constraintEqualToAnchor:footer.centerYAnchor],
            [modelLibStatusLbl.leadingAnchor constraintEqualToAnchor:footer.leadingAnchor constant:24.0],
            [modelLibStatusLbl.trailingAnchor constraintLessThanOrEqualToAnchor:modelLibDoneBtn.leadingAnchor constant:-14.0],

            [modelLibDoneBtn.centerYAnchor constraintEqualToAnchor:footer.centerYAnchor],
            [modelLibDoneBtn.trailingAnchor constraintEqualToAnchor:footer.trailingAnchor constant:-24.0],
        ]];
    }

    void openModelLibraryWindow() {
        ensureModelLibraryWindow();
        if (installedModels.empty() && libSubtab == 0) {
            libSubtab = 1; // Jump straight to Official Catalog when no models are installed yet
        }
        rebuildModelLibraryContent();
        refreshInstalledModelsAsync();
        if (window && !modelLibWindow.isVisible) {
            NSRect parentF = window.frame;
            NSRect f = modelLibWindow.frame;
            f.origin.x = std::round(parentF.origin.x + (parentF.size.width - f.size.width) * 0.5);
            f.origin.y = std::round(parentF.origin.y + (parentF.size.height - f.size.height) * 0.5);
            [modelLibWindow setFrameOrigin:f.origin];
        }
        macui::applyWindowAppearanceForTheme(modelLibWindow, draft.theme);
        [modelLibWindow makeKeyAndOrderFront:nil];
    }

    void setModelLibStatus(const std::string& msg) {
        if (modelLibStatusLbl) modelLibStatusLbl.stringValue = macui::nsFromUtf8(msg);
    }

    void rebuildModelLibraryContent() {
        if (!modelLibWindow || !modelLibScroll) return;
        if (hfQueryTf) {
            hfQueryDraft = macui::utf8FromNs(hfQueryTf.stringValue);
        }
        clearModelLibContentRefs();

        UiLang lang = currentLang();
        modelLibWindow.title = macui::nsFromUtf8(trUtf8(lang, StrId::SetTabModelLibrary));
        if (modelLibTitleLbl) modelLibTitleLbl.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::SetHdrLibTitle));
        if (modelLibAddBtn) modelLibAddBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::SetMacAddLocalGguf));
        if (modelLibFolderBtn) modelLibFolderBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnOpenFolder));
        if (modelLibMirrorLbl) modelLibMirrorLbl.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::SetLibDownloadSource));
        if (modelLibMirrorSeg) {
            modelLibMirrorSeg.selectedSegment = isHfChinaMirror(draft.ai.hfMirrorUrl) ? 1 : 0;
        }
        if (modelLibDoneBtn) modelLibDoneBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::Done));

        uint64_t totalBytes = modelMgr ? modelMgr->totalManagedStorageBytes(installedModels) : 0;
        const char* unit = trUtf8(lang, installedModels.size() == 1 ? StrId::SetModelSingular : StrId::SetModelPlural);
        if (modelLibStorageLbl) {
            modelLibStorageLbl.stringValue = macui::nsFromUtf8(
                formatBytesHuman(totalBytes) + " · " + std::to_string(installedModels.size()) + " " + unit);
        }
        if (modelLibSubSeg) {
            [modelLibSubSeg setLabel:macui::nsFromUtf8(trFmtUtf8(lang, StrId::SetSubTabInstalledFmt, std::to_string(installedModels.size()))) forSegment:0];
            [modelLibSubSeg setLabel:macui::nsFromUtf8(trUtf8(lang, StrId::SetSubTabOfficial)) forSegment:1];
            [modelLibSubSeg setLabel:macui::nsFromUtf8(trUtf8(lang, StrId::SetSubTabHuggingFace)) forSegment:2];
            modelLibSubSeg.selectedSegment = libSubtab;
        }

        HoverDictFlippedView* libDoc = nil;
        const CGFloat libWHint = modelLibScroll.contentView.bounds.size.width;
        NSStackView* stack = createDetachedScrollStack(libWHint, NSEdgeInsetsMake(16, 24, 24, 24), libDoc);

        if (modelMgr) {
            auto snap = modelMgr->downloadState();
            if (snap.active) {
                NSStackView* dlCard = beginSection(stack, "");
                int pct = snap.totalBytes > 0 ? static_cast<int>((snap.downloadedBytes * 100ULL) / snap.totalBytes) : 0;
                NSButton* cBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::Cancel))
                                                    target:delegate action:@selector(onCancelModelDownload:)];
                macui::styleGlassButton(cBtn, true);
                NSStackView* dlRow = [[NSStackView alloc] init];
                dlRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                dlRow.alignment = NSLayoutAttributeCenterY;
                dlRow.spacing = 12.0;
                dlRow.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);
                dlProgressLbl = [NSTextField labelWithString:macui::nsFromUtf8(
                    trFmtUtf8(lang, StrId::SetFooterDownloadingFmt, snap.displayName, std::to_string(pct)))];
                dlProgressLbl.font = macui::uiFont(12.5, NSFontWeightSemibold);
                dlProgressLbl.textColor = [NSColor controlAccentColor];
                [dlProgressLbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
                [dlRow addView:dlProgressLbl inGravity:NSStackViewGravityLeading];
                [dlRow addView:cBtn inGravity:NSStackViewGravityTrailing];
                appendCardRowView(dlCard, dlRow, false);
            }
        }

        const AiProvider activeProv = draft.ai.effectiveProvider();
        const bool isBuiltin = (activeProv == AiProvider::BuiltinLocal);
        const bool usesLocalSpeech = isBuiltin ||
            (activeProv == AiProvider::ExternalLocal && toLowerAscii(trimAscii(draft.ai.externalAsrMode)) != "external");
        const bool usesLocalTts = isBuiltin ||
            (activeProv == AiProvider::ExternalLocal && toLowerAscii(trimAscii(draft.ai.externalTtsMode)) == "builtin");
        const std::string activeVid = modelMgr ? modelMgr->matchActiveVisionId(draft, installedModels) : draft.ai.activeVisionModelId;
        const std::string activeTid = modelMgr ? modelMgr->matchActiveTranslateId(draft, installedModels) : draft.ai.activeTranslateModelId;
        const std::string activeTtsId = draft.ai.activeTtsModelId;
        std::string activeSpeechId = draft.ai.activeSpeechModelId;
        if (activeSpeechId.empty() && usesLocalSpeech && !speechModels.empty()) {
            const InstalledModel* bestSm = nullptr;
            for (const auto& sm : speechModels) {
                if (!bestSm || sm.totalBytes > bestSm->totalBytes) bestSm = &sm;
            }
            if (bestSm) activeSpeechId = bestSm->id;
        }

        if (libSubtab == 0) {
            NSStackView* card = beginSection(stack, trUtf8(lang, StrId::SetSecInstalledModels));
            if (installedModels.empty()) {
                NSStackView* emptyRow = [[NSStackView alloc] init];
                emptyRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                emptyRow.alignment = NSLayoutAttributeCenterY;
                emptyRow.spacing = 12.0;
                emptyRow.edgeInsets = NSEdgeInsetsMake(16, 14, 16, 14);
                [emptyRow addArrangedSubview:macui::makeSymbolBadge(@"tray", [NSColor secondaryLabelColor], 26.0)];
                NSTextField* empty = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::SetNoModelsInstalled))];
                empty.font = macui::uiFont(12.5, NSFontWeightRegular);
                empty.textColor = [NSColor secondaryLabelColor];
                [empty setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
                [emptyRow addArrangedSubview:empty];
                appendCardRowView(card, emptyRow, false);
            } else {
                for (size_t i = 0; i < installedModels.size(); ++i) {
                    const auto& m = installedModels[i];
                    const char* roleLbl = trUtf8(lang,
                        m.role == ModelRole::TextToSpeech ? StrId::SetRoleTts
                            : (m.role == ModelRole::SpeechRecognition ? StrId::SetRoleSpeech
                                : (m.hasVision() ? StrId::SetLibRoleVlm : StrId::SetLibRoleTranslator)));
                    std::string sub = formatBytesHuman(m.totalBytes) + " · " + roleLbl;
                    if (isBuiltin && m.id == activeVid) {
                        sub += std::string(" · ") + trUtf8(lang, activeTid.empty() ? StrId::SetLibInUseActive : StrId::SetLibInUseVision);
                    } else if (isBuiltin && !activeTid.empty() && m.id == activeTid) {
                        sub += std::string(" · ") + trUtf8(lang, StrId::SetLibInUseTranslator);
                    } else if (usesLocalSpeech && !activeSpeechId.empty() && m.id == activeSpeechId) {
                        sub += std::string(" · ") + trUtf8(lang, StrId::SetLibInUseSpeech);
                    } else if (usesLocalTts && !activeTtsId.empty() && m.id == activeTtsId) {
                        sub += std::string(" · ") + trUtf8(lang, StrId::SetLibInUseTts);
                    }
                    NSButton* delBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::Delete))
                                                          target:delegate action:@selector(onDeleteInstalledModel:)];
                    delBtn.tag = static_cast<NSInteger>(i);
                    macui::styleGlassButton(delBtn, true);
                    delBtn.contentTintColor = [NSColor systemRedColor];
                    addControlRow(card, m.displayName, sub, delBtn, i > 0);
                }
            }
        } else if (libSubtab == 1) {
            NSSegmentedControl* filtSeg = [NSSegmentedControl segmentedControlWithLabels:@[
                macui::nsFromUtf8(trUtf8(lang, StrId::SetFilterAll)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetFilterVision)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetFilterTranslators)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetRoleSpeech)),
                macui::nsFromUtf8(trUtf8(lang, StrId::SetRoleTts))
            ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onCatalogFilterChanged:)];
            filtSeg.selectedSegment = catalogFilter;
            [stack addArrangedSubview:filtSeg];

            NSStackView* card = beginSection(stack, trUtf8(lang, StrId::SetSecOfficialCatalog));
            const auto& catalog = getOfficialModelCatalog();
            bool firstRow = true;
            for (size_t i = 0; i < catalog.size(); ++i) {
                const auto& sp = catalog[i];
                if (catalogFilter == 1 && sp.role != ModelRole::VisionAndTranslate) continue;
                if (catalogFilter == 2 && sp.role != ModelRole::TranslatorOnly) continue;
                if (catalogFilter == 3 && sp.role != ModelRole::SpeechRecognition) continue;
                if (catalogFilter == 4 && sp.role != ModelRole::TextToSpeech) continue;
                bool isInstalled = false;
                for (const auto& im : installedModels) {
                    if (im.id == sp.id) { isInstalled = true; break; }
                }
                NSButton* btn = [NSButton buttonWithTitle:macui::nsFromUtf8(
                                        trUtf8(lang, isInstalled ? StrId::SetDictInstalledBadge : StrId::Download))
                                                   target:delegate action:@selector(onDownloadOfficialModel:)];
                btn.tag = static_cast<NSInteger>(i);
                if (!isInstalled) macui::stylePrimaryButton(btn);
                else macui::styleGlassButton(btn, true);
                btn.enabled = !isInstalled && (!modelMgr || !modelMgr->isDownloading());
                if (isInstalled) btn.contentTintColor = [NSColor systemGreenColor];

                std::string tier = wideToUtf8(localizedModelTierBadge(lang, sp.id, sp.tierBadge));
                std::string desc = wideToUtf8(localizedModelSummary(lang, sp.id, sp.summary));
                std::string sub = tier + " · " + formatBytesHuman(sp.approxStorageBytes);
                if (!desc.empty()) sub += "\n" + desc;
                addControlRow(card, sp.displayName, sub, btn, !firstRow);
                firstRow = false;
            }
        } else {
            NSStackView* searchCard = beginSection(stack, trUtf8(lang, StrId::SetSecHfMarket));
            NSStackView* sRow = [[NSStackView alloc] init];
            sRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            sRow.alignment = NSLayoutAttributeCenterY;
            sRow.spacing = 10.0;
            sRow.edgeInsets = NSEdgeInsetsMake(12, 14, 12, 14);

            hfQueryTf = [[NSSearchField alloc] init];
            hfQueryTf.placeholderString = macui::nsFromUtf8(trUtf8(lang, StrId::CueMarketQuery));
            hfQueryTf.stringValue = macui::nsFromUtf8(hfQueryDraft);
            hfQueryTf.font = macui::uiFont(13.0, NSFontWeightRegular);
            hfQueryTf.target = delegate;
            hfQueryTf.action = @selector(onHfSearch:);
            [hfQueryTf setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

            NSButton* sBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnLookup))
                                                target:delegate action:@selector(onHfSearch:)];
            macui::stylePrimaryButton(sBtn);
            [sRow addArrangedSubview:hfQueryTf];
            [sRow addArrangedSubview:sBtn];
            appendCardRowView(searchCard, sRow, false);

            NSStackView* hintRow = [[NSStackView alloc] init];
            hintRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            hintRow.edgeInsets = NSEdgeInsetsMake(8, 14, 10, 14);
            std::string statusTxt = hfLastStatus.empty() ? std::string(trUtf8(lang, StrId::SetMarketEnterRepoHint)) : hfLastStatus;
            hfStatusLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(statusTxt)];
            hfStatusLbl.font = macui::uiFont(12.0, NSFontWeightRegular);
            hfStatusLbl.textColor = [NSColor secondaryLabelColor];
            [hfStatusLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [hintRow addArrangedSubview:hfStatusLbl];
            appendCardRowView(searchCard, hintRow, true);

            if (!hfHits.empty()) {
                NSStackView* hitsCard = beginSection(stack, "");
                for (size_t i = 0; i < hfHits.size() && i < 8; ++i) {
                    NSButton* ib = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetMacInspectBtn))
                                                      target:delegate action:@selector(onHfInspectHit:)];
                    ib.tag = static_cast<NSInteger>(i);
                    macui::styleGlassButton(ib, true);
                    addControlRow(hitsCard, hfHits[i].repoId, "", ib, i > 0);
                }
            }

            if (hfInspect.ok && !hfInspect.modelFiles.empty()) {
                NSStackView* inspCard = beginSection(stack, hfInspect.repoId);
                hfQuantPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
                [hfQuantPop.widthAnchor constraintEqualToConstant:340.0].active = YES;
                for (const auto& f : hfInspect.modelFiles) {
                    std::string item = f.quantLabel + " — " + f.filename + " (" + formatBytesHuman(f.sizeBytes) + ")";
                    [hfQuantPop addItemWithTitle:macui::nsFromUtf8(item)];
                }
                if (hfInspect.defaultModelIdx >= 0 && hfInspect.defaultModelIdx < static_cast<int>(hfInspect.modelFiles.size())) {
                    [hfQuantPop selectItemAtIndex:hfInspect.defaultModelIdx];
                }
                addControlRow(inspCard, "GGUF", "", hfQuantPop, false);

                NSStackView* dlActionRow = [[NSStackView alloc] init];
                dlActionRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                dlActionRow.edgeInsets = NSEdgeInsetsMake(10, 14, 12, 14);
                NSButton* dlBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetMacDownloadSelected))
                                                     target:delegate action:@selector(onHfDownload:)];
                macui::stylePrimaryButton(dlBtn);
                dlBtn.enabled = (!modelMgr || !modelMgr->isDownloading());
                [dlActionRow addView:dlBtn inGravity:NSStackViewGravityTrailing];
                appendCardRowView(inspCard, dlActionRow, true);
            }
        }
        mountScrollDoc(modelLibScroll, libDoc, modelLibDocWidthConstraint, true);
    }

    // -----------------------------------------------------------------------
    // Download Offline Dictionaries Popup Window (Windows DictCatalogDialog parity)
    // -----------------------------------------------------------------------
    void rebindDictDownloadObserver() {
        if (!dictDl) return;
        if (dictObsToken != 0) {
            dictDl->removeProgressObserver(dictObsToken);
            dictObsToken = 0;
        }
        auto token = aliveToken;
        Impl* self = this;
        dictObsToken = dictDl->addProgressObserver([self, token](const DictDownloadSnapshot& snap) {
            DictDownloadSnapshot copy = snap;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire)) return;
                UiLang lang = self->currentLang();
                if (copy.active) {
                    int pct = copy.totalBytes > 0
                        ? static_cast<int>((copy.downloadedBytes * 100ULL) / copy.totalBytes) : 0;
                    std::string stageStr = localizeDictStageUtf8(lang, copy.stageText) + " " + std::to_string(pct) + "%";
                    std::string spd = formatBytesPerSecUtf8(copy.bytesPerSec);
                    if (!spd.empty()) stageStr += " \xC2\xB7 " + spd;

                    if (self->dictActiveRowStageLbl) {
                        self->dictActiveRowStageLbl.stringValue = macui::nsFromUtf8(stageStr);
                    }
                    if (self->dictActiveRowBar) {
                        self->dictActiveRowBar.indeterminate = (copy.totalBytes == 0);
                        self->dictActiveRowBar.doubleValue = std::clamp<double>(pct, 0.0, 100.0);
                    }
                    std::string footStr = trFmtUtf8(lang, StrId::SetFooterDownloadingFmt, copy.displayName, std::to_string(pct));
                    if (!spd.empty()) footStr += " \xC2\xB7 " + spd;
                    if (self->dictCatalogStatusLbl) {
                        self->dictCatalogStatusLbl.stringValue = macui::nsFromUtf8(footStr);
                        self->dictCatalogStatusLbl.textColor = [NSColor controlAccentColor];
                    }
                    if (self->dictDlStatusLbl) {
                        self->dictDlStatusLbl.stringValue = macui::nsFromUtf8(copy.displayName + " \xC2\xB7 " + stageStr);
                    }
                    if (self->dictTabProgressBar) {
                        self->dictTabProgressBar.indeterminate = (copy.totalBytes == 0);
                        self->dictTabProgressBar.doubleValue = std::clamp<double>(pct, 0.0, 100.0);
                    }
                } else if (copy.finished) {
                    if (copy.ok && !copy.installedPath.empty()) {
                        if (!copy.dictId.empty()) {
                            self->cachedCatalogDictPaths[copy.dictId] = copy.installedPath;
                        }
                        if (std::find(self->draft.dictionaries.begin(), self->draft.dictionaries.end(), copy.installedPath) ==
                            self->draft.dictionaries.end()) {
                            self->draft.dictionaries.push_back(copy.installedPath);
                        }
                        self->syncUseSystemDictionaryFlag();
                        self->applyDraftIfChanged();
                        self->dictCatalogNotice = "\xE2\x9C\x93 " + copy.displayName;
                        if (self->dictCatalogStatusLbl) {
                            self->dictCatalogStatusLbl.stringValue = macui::nsFromUtf8(self->dictCatalogNotice);
                            self->dictCatalogStatusLbl.textColor = [NSColor systemGreenColor];
                        }
                        self->refreshDictDiscoveryAsync();
                    } else if (copy.cancelled) {
                        self->dictCatalogNotice = trUtf8(lang, StrId::SetFooterDownloadCancelled);
                        if (self->dictCatalogStatusLbl) {
                            self->dictCatalogStatusLbl.stringValue = macui::nsFromUtf8(self->dictCatalogNotice);
                            self->dictCatalogStatusLbl.textColor = [NSColor secondaryLabelColor];
                        }
                    } else {
                        self->dictCatalogNotice = trFmtUtf8(lang, StrId::SetFooterDownloadFailedFmt, copy.error);
                        if (self->dictCatalogStatusLbl) {
                            self->dictCatalogStatusLbl.stringValue = macui::nsFromUtf8(self->dictCatalogNotice);
                            self->dictCatalogStatusLbl.textColor = [NSColor systemRedColor];
                        }
                    }
                    self->tabDirty[3] = true;
                    if (self->open && self->activeTab == 3) self->presentActiveTab(false, false);
                    if (self->dictCatalogWindow && self->dictCatalogWindow.isVisible) {
                        self->rebuildDictCatalogListOnly();
                    }
                }
            });
        });
    }

    void ensureDictCatalogWindow() {
        if (dictCatalogWindow) return;

        dictCatalogWindow = [[HoverDictStandardWindow alloc] initWithContentRect:NSMakeRect(0, 0, 740, 600)
                                                                       styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                                                  NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView)
                                                                         backing:NSBackingStoreBuffered
                                                                           defer:NO];
        dictCatalogWindow.titlebarAppearsTransparent = YES;
        dictCatalogWindow.titleVisibility = NSWindowTitleHidden;
        dictCatalogWindow.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
        dictCatalogWindow.minSize = NSMakeSize(640, 480);
        dictCatalogWindow.delegate = delegate;
        dictCatalogWindow.releasedWhenClosed = NO;

        macui::installWindowBackdrop(dictCatalogWindow, NSVisualEffectMaterialUnderWindowBackground);
        NSView* root = dictCatalogWindow.contentView;

        NSStackView* topBar = [[NSStackView alloc] init];
        topBar.orientation = NSUserInterfaceLayoutOrientationVertical;
        topBar.alignment = NSLayoutAttributeLeading;
        topBar.spacing = 12.0;
        topBar.edgeInsets = NSEdgeInsetsMake(34, 24, 14, 24);
        topBar.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:topBar];

        // Title + subtitle + catalog count badge
        NSStackView* hdrRow = [[NSStackView alloc] init];
        hdrRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        hdrRow.alignment = NSLayoutAttributeCenterY;
        hdrRow.spacing = 12.0;

        NSStackView* titles = [[NSStackView alloc] init];
        titles.orientation = NSUserInterfaceLayoutOrientationVertical;
        titles.alignment = NSLayoutAttributeLeading;
        titles.spacing = 2.0;
        [titles setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

        dictCatalogTitleLbl = [NSTextField labelWithString:@""];
        dictCatalogTitleLbl.font = macui::uiFont(18.0, NSFontWeightBold);
        dictCatalogTitleLbl.textColor = [NSColor labelColor];
        [titles addArrangedSubview:dictCatalogTitleLbl];

        dictCatalogSubLbl = [NSTextField wrappingLabelWithString:@""];
        dictCatalogSubLbl.font = macui::uiFont(12.0, NSFontWeightRegular);
        dictCatalogSubLbl.textColor = [NSColor secondaryLabelColor];
        [dictCatalogSubLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [titles addArrangedSubview:dictCatalogSubLbl];

        dictCatalogCountLbl = [NSTextField labelWithString:@""];
        dictCatalogCountLbl.font = macui::uiFont(11.5, NSFontWeightSemibold);
        dictCatalogCountLbl.textColor = [NSColor controlAccentColor];
        [dictCatalogCountLbl setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];

        [hdrRow addView:titles inGravity:NSStackViewGravityLeading];
        [hdrRow addView:dictCatalogCountLbl inGravity:NSStackViewGravityTrailing];
        pinFullWidth(topBar, hdrRow);

        // Filter Card: Source Language <-> Target Language + Search + Show All
        NSBox* filterBox = macui::makeGroupedCardBox(10.0);
        NSStackView* filterCol = [[NSStackView alloc] init];
        filterCol.orientation = NSUserInterfaceLayoutOrientationVertical;
        filterCol.alignment = NSLayoutAttributeLeading;
        filterCol.spacing = 10.0;
        filterCol.edgeInsets = NSEdgeInsetsMake(12, 14, 12, 14);
        filterCol.translatesAutoresizingMaskIntoConstraints = NO;
        [filterBox.contentView addSubview:filterCol];
        [NSLayoutConstraint activateConstraints:@[
            [filterCol.topAnchor constraintEqualToAnchor:filterBox.contentView.topAnchor],
            [filterCol.bottomAnchor constraintEqualToAnchor:filterBox.contentView.bottomAnchor],
            [filterCol.leadingAnchor constraintEqualToAnchor:filterBox.contentView.leadingAnchor],
            [filterCol.trailingAnchor constraintEqualToAnchor:filterBox.contentView.trailingAnchor],
        ]];

        NSStackView* langRow = [[NSStackView alloc] init];
        langRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        langRow.alignment = NSLayoutAttributeBottom;
        langRow.spacing = 10.0;

        NSStackView* srcCol = [[NSStackView alloc] init];
        srcCol.orientation = NSUserInterfaceLayoutOrientationVertical;
        srcCol.alignment = NSLayoutAttributeLeading;
        srcCol.spacing = 4.0;
        dictSourceLbl = [NSTextField labelWithString:@""];
        dictSourceLbl.font = macui::uiFont(11.5, NSFontWeightMedium);
        dictSourceLbl.textColor = [NSColor secondaryLabelColor];
        dictSourcePop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        dictSourcePop.target = delegate;
        dictSourcePop.action = @selector(onDictCatalogSourceChanged:);
        [srcCol addArrangedSubview:dictSourceLbl];
        [srcCol addArrangedSubview:dictSourcePop];
        [dictSourcePop.leadingAnchor constraintEqualToAnchor:srcCol.leadingAnchor].active = YES;
        [dictSourcePop.trailingAnchor constraintEqualToAnchor:srcCol.trailingAnchor].active = YES;

        dictSwapBtn = [NSButton buttonWithTitle:@"\xE2\x87\x84" target:delegate action:@selector(onSwapDictCatalogLangs:)];
        macui::styleGlassButton(dictSwapBtn, true);
        [dictSwapBtn.widthAnchor constraintEqualToConstant:36.0].active = YES;

        NSStackView* tgtCol = [[NSStackView alloc] init];
        tgtCol.orientation = NSUserInterfaceLayoutOrientationVertical;
        tgtCol.alignment = NSLayoutAttributeLeading;
        tgtCol.spacing = 4.0;
        dictTargetLbl = [NSTextField labelWithString:@""];
        dictTargetLbl.font = macui::uiFont(11.5, NSFontWeightMedium);
        dictTargetLbl.textColor = [NSColor secondaryLabelColor];
        dictTargetPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        dictTargetPop.target = delegate;
        dictTargetPop.action = @selector(onDictCatalogTargetChanged:);
        [tgtCol addArrangedSubview:dictTargetLbl];
        [tgtCol addArrangedSubview:dictTargetPop];
        [dictTargetPop.leadingAnchor constraintEqualToAnchor:tgtCol.leadingAnchor].active = YES;
        [dictTargetPop.trailingAnchor constraintEqualToAnchor:tgtCol.trailingAnchor].active = YES;

        [langRow addArrangedSubview:srcCol];
        [langRow addArrangedSubview:dictSwapBtn];
        [langRow addArrangedSubview:tgtCol];
        [srcCol.widthAnchor constraintEqualToAnchor:tgtCol.widthAnchor].active = YES;
        langRow.translatesAutoresizingMaskIntoConstraints = NO;
        [filterCol addArrangedSubview:langRow];
        [langRow.leadingAnchor constraintEqualToAnchor:filterCol.leadingAnchor constant:14.0].active = YES;
        [langRow.trailingAnchor constraintEqualToAnchor:filterCol.trailingAnchor constant:-14.0].active = YES;

        NSStackView* searchRow = [[NSStackView alloc] init];
        searchRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        searchRow.alignment = NSLayoutAttributeCenterY;
        searchRow.spacing = 10.0;

        dictSearchField = [[NSSearchField alloc] init];
        dictSearchField.font = macui::uiFont(13.0, NSFontWeightRegular);
        dictSearchField.delegate = delegate;
        [dictSearchField setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

        dictShowAllBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onResetDictCatalogFilters:)];
        macui::styleGlassButton(dictShowAllBtn, true);

        [searchRow addArrangedSubview:dictSearchField];
        [searchRow addArrangedSubview:dictShowAllBtn];
        searchRow.translatesAutoresizingMaskIntoConstraints = NO;
        [filterCol addArrangedSubview:searchRow];
        [searchRow.leadingAnchor constraintEqualToAnchor:filterCol.leadingAnchor constant:14.0].active = YES;
        [searchRow.trailingAnchor constraintEqualToAnchor:filterCol.trailingAnchor constant:-14.0].active = YES;

        pinFullWidth(topBar, filterBox);

        NSBox* topSep = macui::makeHairlineSeparator();
        [root addSubview:topSep];

        dictCatalogScroll = [[NSScrollView alloc] init];
        dictCatalogScroll.hasVerticalScroller = YES;
        dictCatalogScroll.hasHorizontalScroller = NO;
        dictCatalogScroll.drawsBackground = NO;
        dictCatalogScroll.autohidesScrollers = YES;
        dictCatalogScroll.borderType = NSNoBorder;
        dictCatalogScroll.automaticallyAdjustsContentInsets = NO;
        dictCatalogScroll.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:dictCatalogScroll];

        NSBox* botSep = macui::makeHairlineSeparator();
        [root addSubview:botSep];

        NSView* footer = [[NSView alloc] init];
        footer.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:footer];

        dictImportLocalBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onAddDictFile:)];
        macui::styleGlassButton(dictImportLocalBtn, true);
        dictImportLocalBtn.translatesAutoresizingMaskIntoConstraints = NO;
        [footer addSubview:dictImportLocalBtn];

        dictCatalogStatusLbl = [NSTextField labelWithString:@""];
        dictCatalogStatusLbl.font = macui::uiFont(12.0, NSFontWeightRegular);
        dictCatalogStatusLbl.textColor = [NSColor secondaryLabelColor];
        dictCatalogStatusLbl.lineBreakMode = NSLineBreakByTruncatingTail;
        dictCatalogStatusLbl.translatesAutoresizingMaskIntoConstraints = NO;
        [dictCatalogStatusLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [footer addSubview:dictCatalogStatusLbl];

        dictCatalogDoneBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onCloseDictCatalog:)];
        macui::stylePrimaryButton(dictCatalogDoneBtn);
        dictCatalogDoneBtn.controlSize = NSControlSizeLarge;
        dictCatalogDoneBtn.keyEquivalent = @"\x1b";
        dictCatalogDoneBtn.translatesAutoresizingMaskIntoConstraints = NO;
        [footer addSubview:dictCatalogDoneBtn];

        [NSLayoutConstraint activateConstraints:@[
            [topBar.topAnchor constraintEqualToAnchor:root.topAnchor],
            [topBar.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [topBar.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],

            [topSep.topAnchor constraintEqualToAnchor:topBar.bottomAnchor],
            [topSep.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20.0],
            [topSep.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20.0],

            [dictCatalogScroll.topAnchor constraintEqualToAnchor:topSep.bottomAnchor],
            [dictCatalogScroll.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [dictCatalogScroll.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [dictCatalogScroll.bottomAnchor constraintEqualToAnchor:botSep.topAnchor],

            [botSep.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20.0],
            [botSep.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20.0],
            [botSep.bottomAnchor constraintEqualToAnchor:footer.topAnchor],

            [footer.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [footer.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [footer.bottomAnchor constraintEqualToAnchor:root.bottomAnchor],
            [footer.heightAnchor constraintEqualToConstant:54.0],

            [dictImportLocalBtn.centerYAnchor constraintEqualToAnchor:footer.centerYAnchor],
            [dictImportLocalBtn.leadingAnchor constraintEqualToAnchor:footer.leadingAnchor constant:24.0],

            [dictCatalogStatusLbl.centerYAnchor constraintEqualToAnchor:footer.centerYAnchor],
            [dictCatalogStatusLbl.leadingAnchor constraintEqualToAnchor:dictImportLocalBtn.trailingAnchor constant:12.0],
            [dictCatalogStatusLbl.trailingAnchor constraintLessThanOrEqualToAnchor:dictCatalogDoneBtn.leadingAnchor constant:-14.0],

            [dictCatalogDoneBtn.centerYAnchor constraintEqualToAnchor:footer.centerYAnchor],
            [dictCatalogDoneBtn.trailingAnchor constraintEqualToAnchor:footer.trailingAnchor constant:-24.0],
        ]];
    }

    void populateDictLanguagePopups() {
        UiLang lang = currentLang();
        if (dictSourcePop) {
            [dictSourcePop removeAllItems];
            dictSourceLangCodes.clear();
            dictSourceLangCodes.push_back("");
            [dictSourcePop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictAllLanguages))];
            int selIdx = 0;
            for (const auto& code : collectDictCatalogLanguages(dictFullCatalog, /*isSource=*/true)) {
                dictSourceLangCodes.push_back(code);
                [dictSourcePop addItemWithTitle:macui::nsFromUtf8(wideToUtf8(localizedDictLanguageName(lang, code)))];
                if (code == dictSourceFilter) selIdx = static_cast<int>(dictSourceLangCodes.size()) - 1;
            }
            if (selIdx == 0 && !dictSourceFilter.empty()) dictSourceFilter.clear();
            [dictSourcePop selectItemAtIndex:selIdx];
        }
        if (dictTargetPop) {
            [dictTargetPop removeAllItems];
            dictTargetLangCodes.clear();
            dictTargetLangCodes.push_back("");
            [dictTargetPop addItemWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictAllLanguages))];
            int selIdx = 0;
            for (const auto& code : collectDictCatalogLanguages(dictFullCatalog, /*isSource=*/false)) {
                dictTargetLangCodes.push_back(code);
                [dictTargetPop addItemWithTitle:macui::nsFromUtf8(wideToUtf8(localizedDictLanguageName(lang, code)))];
                if (code == dictTargetFilter) selIdx = static_cast<int>(dictTargetLangCodes.size()) - 1;
            }
            if (selIdx == 0 && !dictTargetFilter.empty()) dictTargetFilter.clear();
            [dictTargetPop selectItemAtIndex:selIdx];
        }
    }

    void updateDictCatalogFilterBadges() {
        UiLang lang = currentLang();
        if (dictCatalogCountLbl) {
            std::string badge = dictCatalogLoading
                ? std::string(trUtf8(lang, StrId::DlgDictLoadingMore))
                : trFmtUtf8(lang, StrId::DlgDictCatalogCountFmt, std::to_string(dictFullCatalog.size()));
            dictCatalogCountLbl.stringValue = macui::nsFromUtf8(badge);
            dictCatalogCountLbl.textColor = dictLiveCatalogLoaded ? [NSColor controlAccentColor] : [NSColor secondaryLabelColor];
        }
        if (dictShowAllBtn) {
            dictShowAllBtn.enabled = (!dictSourceFilter.empty() || !dictTargetFilter.empty() || !dictSearchQuery.empty());
        }
    }

    void rebuildDictCatalogListOnly() {
        if (!dictCatalogWindow || !dictCatalogScroll) return;
        dictActiveRowStageLbl = nil;
        dictActiveRowBar = nil;
        updateDictCatalogFilterBadges();

        UiLang lang = currentLang();
        dictFilteredCatalog = filterDictCatalog(dictFullCatalog, dictSourceFilter, dictTargetFilter, dictSearchQuery);
        DictDownloadSnapshot dlSnap = dictDl ? dictDl->downloadState() : DictDownloadSnapshot{};

        HoverDictFlippedView* catDoc = nil;
        const CGFloat wHint = dictCatalogScroll.contentView.bounds.size.width;
        NSStackView* stack = createDetachedScrollStack(wHint, NSEdgeInsetsMake(16, 24, 24, 24), catDoc);

        if (dictFilteredCatalog.empty()) {
            NSStackView* card = beginSection(stack, "");
            NSStackView* emptyCol = [[NSStackView alloc] init];
            emptyCol.orientation = NSUserInterfaceLayoutOrientationVertical;
            emptyCol.alignment = NSLayoutAttributeCenterX;
            emptyCol.spacing = 10.0;
            emptyCol.edgeInsets = NSEdgeInsetsMake(28, 24, 28, 24);

            NSTextField* t = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictEmptyTitle))];
            t.font = macui::uiFont(13.5, NSFontWeightSemibold);
            t.textColor = [NSColor labelColor];
            t.alignment = NSTextAlignmentCenter;
            [emptyCol addArrangedSubview:t];

            NSTextField* h = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictEmptyHint))];
            h.font = macui::uiFont(12.0, NSFontWeightRegular);
            h.textColor = [NSColor secondaryLabelColor];
            h.alignment = NSTextAlignmentCenter;
            [h setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [emptyCol addArrangedSubview:h];

            NSButton* showBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictShowAllBtn))
                                                   target:delegate action:@selector(onResetDictCatalogFilters:)];
            macui::stylePrimaryButton(showBtn);
            [emptyCol addArrangedSubview:showBtn];
            appendCardRowView(card, emptyCol, false);
        } else {
            NSStackView* card = beginSection(stack, "");
            for (size_t i = 0; i < dictFilteredCatalog.size(); ++i) {
                const auto& sp = dictFilteredCatalog[i];
                const bool installed = isCatalogSpecInstalled(sp);
                const bool downloading = dlSnap.active && dlSnap.dictId == sp.id;

                std::string pairStr = upperAsciiCode(sp.sourceLang) + " \xE2\x86\x92 " + upperAsciiCode(sp.targetLang);
                if (!sp.altTargetLang.empty()) pairStr += "/" + upperAsciiCode(sp.altTargetLang);
                std::string wordsStr = wideToUtf8(localizedDictWordsLabel(lang, sp.approxHeadwords, sp.approxEntriesLabel));
                std::string titleStr = "[" + pairStr + "]  " + sp.displayName + "   \xC2\xB7   " +
                                       wordsStr + " \xC2\xB7 " + formatBytesHuman(sp.approxDownloadBytes);

                if (downloading) {
                    NSStackView* rowCol = [[NSStackView alloc] init];
                    rowCol.orientation = NSUserInterfaceLayoutOrientationVertical;
                    rowCol.alignment = NSLayoutAttributeLeading;
                    rowCol.spacing = 6.0;
                    rowCol.edgeInsets = NSEdgeInsetsMake(10, 14, 12, 14);

                    NSStackView* topRow = [[NSStackView alloc] init];
                    topRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                    topRow.alignment = NSLayoutAttributeCenterY;
                    topRow.spacing = 12.0;

                    NSStackView* leftTxt = [[NSStackView alloc] init];
                    leftTxt.orientation = NSUserInterfaceLayoutOrientationVertical;
                    leftTxt.alignment = NSLayoutAttributeLeading;
                    leftTxt.spacing = 2.0;
                    [leftTxt setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

                    NSTextField* tl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(titleStr)];
                    tl.font = macui::uiFont(13.0, NSFontWeightSemibold);
                    tl.textColor = [NSColor labelColor];
                    [leftTxt addArrangedSubview:tl];

                    int pct = dlSnap.totalBytes > 0
                        ? static_cast<int>((dlSnap.downloadedBytes * 100ULL) / dlSnap.totalBytes) : 0;
                    std::string st = localizeDictStageUtf8(lang, dlSnap.stageText) + " " + std::to_string(pct) + "%";
                    std::string spd = formatBytesPerSecUtf8(dlSnap.bytesPerSec);
                    if (!spd.empty()) st += " \xC2\xB7 " + spd;

                    dictActiveRowStageLbl = [NSTextField labelWithString:macui::nsFromUtf8(st)];
                    dictActiveRowStageLbl.font = macui::uiFont(11.5, NSFontWeightMedium);
                    dictActiveRowStageLbl.textColor = [NSColor controlAccentColor];
                    [leftTxt addArrangedSubview:dictActiveRowStageLbl];

                    NSButton* cancelBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::Cancel))
                                                             target:delegate action:@selector(onCancelDictDownload:)];
                    macui::styleGlassButton(cancelBtn, true);
                    cancelBtn.contentTintColor = [NSColor systemRedColor];

                    [topRow addView:leftTxt inGravity:NSStackViewGravityLeading];
                    [topRow addView:cancelBtn inGravity:NSStackViewGravityTrailing];
                    topRow.translatesAutoresizingMaskIntoConstraints = NO;
                    [rowCol addArrangedSubview:topRow];
                    [topRow.leadingAnchor constraintEqualToAnchor:rowCol.leadingAnchor constant:14.0].active = YES;
                    [topRow.trailingAnchor constraintEqualToAnchor:rowCol.trailingAnchor constant:-14.0].active = YES;

                    dictActiveRowBar = [[NSProgressIndicator alloc] init];
                    dictActiveRowBar.style = NSProgressIndicatorStyleBar;
                    dictActiveRowBar.minValue = 0.0;
                    dictActiveRowBar.maxValue = 100.0;
                    dictActiveRowBar.indeterminate = (dlSnap.totalBytes == 0);
                    dictActiveRowBar.doubleValue = std::clamp<double>(pct, 0.0, 100.0);
                    if (dictActiveRowBar.indeterminate) [dictActiveRowBar startAnimation:nil];
                    dictActiveRowBar.translatesAutoresizingMaskIntoConstraints = NO;
                    [rowCol addArrangedSubview:dictActiveRowBar];
                    [dictActiveRowBar.leadingAnchor constraintEqualToAnchor:rowCol.leadingAnchor constant:14.0].active = YES;
                    [dictActiveRowBar.trailingAnchor constraintEqualToAnchor:rowCol.trailingAnchor constant:-14.0].active = YES;

                    appendCardRowView(card, rowCol, i > 0);
                } else {
                    std::string sumStr = wideToUtf8(localizedDictSummary(lang, sp.id, sp.approxHeadwords, sp.summary));
                    NSButton* btn = nil;
                    if (installed) {
                        btn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetDictInstalledBadge))
                                                 target:nil action:nil];
                        macui::styleGlassButton(btn, true);
                        btn.enabled = NO;
                        btn.contentTintColor = [NSColor systemGreenColor];
                    } else {
                        const bool busy = dlSnap.active;
                        btn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, busy ? StrId::Busy : StrId::Download))
                                                 target:delegate action:@selector(onDownloadCatalogDict:)];
                        btn.tag = static_cast<NSInteger>(i);
                        if (!busy) macui::stylePrimaryButton(btn);
                        else macui::styleGlassButton(btn, true);
                        btn.enabled = !busy;
                    }
                    addControlRow(card, titleStr, sumStr, btn, i > 0);
                }
            }
        }
        mountScrollDoc(dictCatalogScroll, catDoc, dictCatalogDocWidthConstraint, true);
    }

    void rebuildDictCatalogChromeAndList() {
        if (!dictCatalogWindow) return;
        UiLang lang = currentLang();
        dictCatalogWindow.title = macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictTitle));
        if (dictCatalogTitleLbl) dictCatalogTitleLbl.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictTitle));
        if (dictCatalogSubLbl) dictCatalogSubLbl.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictSub));
        if (dictSourceLbl) dictSourceLbl.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictSourceLang));
        if (dictTargetLbl) dictTargetLbl.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictTargetLang));
        if (dictSearchField) {
            dictSearchField.placeholderString = macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictSearchCue));
            NSString* expected = macui::nsFromUtf8(dictSearchQuery);
            if (![dictSearchField.stringValue isEqualToString:expected]) {
                dictSearchField.stringValue = expected;
            }
        }
        if (dictShowAllBtn) dictShowAllBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictShowAllBtn));
        if (dictImportLocalBtn) dictImportLocalBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictImportLocalBtn));
        if (dictCatalogDoneBtn) dictCatalogDoneBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::Done));
        populateDictLanguagePopups();
        rebuildDictCatalogListOnly();
    }

    void startLiveDictCatalogFetchAsync() {
        if (dictLiveCatalogLoaded) return;
        dictCatalogLoading = true;
        updateDictCatalogFilterBadges();
        const uint64_t gen = ++dictLiveFetchGen;
        auto token = aliveToken;
        Impl* self = this;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            std::vector<OfficialDictSpec> merged;
            std::string err;
            bool ok = fetchLiveFreeDictCatalog(merged, err, nullptr);
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire) || self->dictLiveFetchGen != gen) return;
                self->dictCatalogLoading = false;
                if (!merged.empty()) {
                    self->dictFullCatalog = std::move(merged);
                    self->dictLiveCatalogLoaded = ok;
                    self->refreshDictDiscoveryAsync();
                }
                if (self->dictCatalogWindow && self->dictCatalogWindow.isVisible) {
                    self->populateDictLanguagePopups();
                    self->rebuildDictCatalogListOnly();
                }
            });
        });
    }

    void openDictCatalogWindow() {
        ensureDictCatalogWindow();
        if (dictFullCatalog.empty()) {
            dictFullCatalog = getOfficialDictCatalog();
        }
        if (!dictCatalogFiltersInitialized) {
            dictSourceFilter = draft.sourceLanguages.empty() ? "en" : normalizeSourceLanguageCode(draft.sourceLanguages[0]);
            dictTargetFilter = targetLanguageNameToShortCode(draft.targetLanguage);
            dictSearchQuery.clear();
            dictCatalogFiltersInitialized = true;
        }
        rebuildDictCatalogChromeAndList();
        refreshDictDiscoveryAsync();
        startLiveDictCatalogFetchAsync();

        if (window && !dictCatalogWindow.isVisible) {
            NSRect parentF = window.frame;
            NSRect f = dictCatalogWindow.frame;
            f.origin.x = std::round(parentF.origin.x + (parentF.size.width - f.size.width) * 0.5);
            f.origin.y = std::round(parentF.origin.y + (parentF.size.height - f.size.height) * 0.5);
            [dictCatalogWindow setFrameOrigin:f.origin];
        }
        macui::applyWindowAppearanceForTheme(dictCatalogWindow, draft.theme);
        [dictCatalogWindow makeKeyAndOrderFront:nil];
    }

    // -----------------------------------------------------------------------
    // Include macOS Dictionaries Picker Window
    // -----------------------------------------------------------------------
    void ensureSysDictWindow() {
        if (sysDictWindow) return;

        sysDictWindow = [[HoverDictStandardWindow alloc] initWithContentRect:NSMakeRect(0, 0, 620, 500)
                                                                   styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                                              NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView)
                                                                     backing:NSBackingStoreBuffered
                                                                       defer:NO];
        sysDictWindow.titlebarAppearsTransparent = YES;
        sysDictWindow.titleVisibility = NSWindowTitleHidden;
        sysDictWindow.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
        sysDictWindow.minSize = NSMakeSize(520, 380);
        sysDictWindow.delegate = delegate;
        sysDictWindow.releasedWhenClosed = NO;

        macui::installWindowBackdrop(sysDictWindow, NSVisualEffectMaterialUnderWindowBackground);
        NSView* root = sysDictWindow.contentView;

        NSStackView* topBar = [[NSStackView alloc] init];
        topBar.orientation = NSUserInterfaceLayoutOrientationVertical;
        topBar.alignment = NSLayoutAttributeLeading;
        topBar.spacing = 12.0;
        topBar.edgeInsets = NSEdgeInsetsMake(34, 24, 14, 24);
        topBar.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:topBar];

        sysDictTitleLbl = [NSTextField labelWithString:@""];
        sysDictTitleLbl.font = macui::uiFont(18.0, NSFontWeightBold);
        sysDictTitleLbl.textColor = [NSColor labelColor];
        [topBar addArrangedSubview:sysDictTitleLbl];

        sysDictSubLbl = [NSTextField wrappingLabelWithString:@""];
        sysDictSubLbl.font = macui::uiFont(12.0, NSFontWeightRegular);
        sysDictSubLbl.textColor = [NSColor secondaryLabelColor];
        [sysDictSubLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        pinFullWidth(topBar, sysDictSubLbl);

        NSStackView* filterRow = [[NSStackView alloc] init];
        filterRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        filterRow.alignment = NSLayoutAttributeCenterY;
        filterRow.spacing = 10.0;

        sysDictSearchField = [[NSSearchField alloc] init];
        sysDictSearchField.font = macui::uiFont(13.0, NSFontWeightRegular);
        sysDictSearchField.delegate = delegate;
        [sysDictSearchField setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

        sysDictIncludeAllBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onIncludeAllActiveSysDicts:)];
        macui::styleGlassButton(sysDictIncludeAllBtn, true);

        [filterRow addArrangedSubview:sysDictSearchField];
        [filterRow addArrangedSubview:sysDictIncludeAllBtn];
        pinFullWidth(topBar, filterRow);

        NSBox* topSep = macui::makeHairlineSeparator();
        [root addSubview:topSep];

        sysDictScroll = [[NSScrollView alloc] init];
        sysDictScroll.hasVerticalScroller = YES;
        sysDictScroll.hasHorizontalScroller = NO;
        sysDictScroll.drawsBackground = NO;
        sysDictScroll.autohidesScrollers = YES;
        sysDictScroll.borderType = NSNoBorder;
        sysDictScroll.automaticallyAdjustsContentInsets = NO;
        sysDictScroll.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:sysDictScroll];

        NSBox* botSep = macui::makeHairlineSeparator();
        [root addSubview:botSep];

        NSView* footer = [[NSView alloc] init];
        footer.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:footer];

        sysDictDoneBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onCloseSysDictPicker:)];
        macui::stylePrimaryButton(sysDictDoneBtn);
        sysDictDoneBtn.controlSize = NSControlSizeLarge;
        sysDictDoneBtn.keyEquivalent = @"\x1b";
        sysDictDoneBtn.translatesAutoresizingMaskIntoConstraints = NO;
        [footer addSubview:sysDictDoneBtn];

        [NSLayoutConstraint activateConstraints:@[
            [topBar.topAnchor constraintEqualToAnchor:root.topAnchor],
            [topBar.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [topBar.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],

            [topSep.topAnchor constraintEqualToAnchor:topBar.bottomAnchor],
            [topSep.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20.0],
            [topSep.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20.0],

            [sysDictScroll.topAnchor constraintEqualToAnchor:topSep.bottomAnchor],
            [sysDictScroll.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [sysDictScroll.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [sysDictScroll.bottomAnchor constraintEqualToAnchor:botSep.topAnchor],

            [botSep.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20.0],
            [botSep.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20.0],
            [botSep.bottomAnchor constraintEqualToAnchor:footer.topAnchor],

            [footer.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [footer.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [footer.bottomAnchor constraintEqualToAnchor:root.bottomAnchor],
            [footer.heightAnchor constraintEqualToConstant:54.0],

            [sysDictDoneBtn.centerYAnchor constraintEqualToAnchor:footer.centerYAnchor],
            [sysDictDoneBtn.trailingAnchor constraintEqualToAnchor:footer.trailingAnchor constant:-24.0],
        ]];
    }

    void rebuildSysDictPickerListOnly() {
        if (!sysDictWindow || !sysDictScroll) return;
        UiLang lang = currentLang();
        const std::string q = toLowerUtf8(trimAscii(sysDictSearchQuery), false);

        filteredSysDicts.clear();
        bool anyMissingActive = false;
        for (const auto& info : cachedInstalledSysDicts) {
            const bool already = std::find(draft.dictionaries.begin(), draft.dictionaries.end(), info.token) != draft.dictionaries.end();
            if (info.activeInOs && !already) anyMissingActive = true;
            if (!q.empty()) {
                std::string hay = toLowerUtf8(info.displayName + " " + info.shortName + " " + info.id, false);
                if (hay.find(q) == std::string::npos) continue;
            }
            filteredSysDicts.push_back(info);
        }
        if (sysDictIncludeAllBtn) sysDictIncludeAllBtn.enabled = anyMissingActive;

        HoverDictFlippedView* sysDoc = nil;
        const CGFloat wHint = sysDictScroll.contentView.bounds.size.width;
        NSStackView* stack = createDetachedScrollStack(wHint, NSEdgeInsetsMake(16, 24, 24, 24), sysDoc);
        NSStackView* card = beginSection(stack, "");

        if (filteredSysDicts.empty()) {
            NSStackView* emptyRow = [[NSStackView alloc] init];
            emptyRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            emptyRow.alignment = NSLayoutAttributeCenterY;
            emptyRow.edgeInsets = NSEdgeInsetsMake(16, 14, 16, 14);
            NSTextField* lbl = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::SetNoDictsConfigured))];
            lbl.font = macui::uiFont(12.5, NSFontWeightRegular);
            lbl.textColor = [NSColor secondaryLabelColor];
            [emptyRow addArrangedSubview:lbl];
            appendCardRowView(card, emptyRow, false);
        } else {
            for (size_t i = 0; i < filteredSysDicts.size(); ++i) {
                const auto& info = filteredSysDicts[i];
                const bool included = std::find(draft.dictionaries.begin(), draft.dictionaries.end(), info.token) != draft.dictionaries.end();
                std::string sub = !info.shortName.empty() ? info.shortName : info.id;
                if (info.activeInOs) sub += " \xC2\xB7 Dictionary.app";

                NSView* trailing = nil;
                if (included) {
                    NSStackView* acts = [[NSStackView alloc] init];
                    acts.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                    acts.alignment = NSLayoutAttributeCenterY;
                    acts.spacing = 6.0;

                    NSTextField* badge = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::SetDictInstalledBadge))];
                    badge.font = macui::uiFont(12.0, NSFontWeightSemibold);
                    badge.textColor = [NSColor systemGreenColor];

                    NSButton* rmBtn = [NSButton buttonWithImage:macui::symbolImage(@"trash", nil, 11.5)
                                                         target:delegate action:@selector(onRemoveSysDictAtRow:)];
                    rmBtn.tag = static_cast<NSInteger>(i);
                    rmBtn.toolTip = macui::nsFromUtf8(trUtf8(lang, StrId::Remove));
                    rmBtn.contentTintColor = [NSColor systemRedColor];
                    macui::styleGlassButton(rmBtn, true);

                    [acts addArrangedSubview:badge];
                    [acts addArrangedSubview:rmBtn];
                    trailing = acts;
                } else {
                    NSButton* addBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::DlgMacSysDictAddBtn))
                                                          target:delegate action:@selector(onIncludeSysDictAtRow:)];
                    addBtn.tag = static_cast<NSInteger>(i);
                    macui::stylePrimaryButton(addBtn);
                    trailing = addBtn;
                }
                addControlRow(card, info.displayName, sub, trailing, i > 0);
            }
        }
        mountScrollDoc(sysDictScroll, sysDoc, sysDictDocWidthConstraint, true);
    }

    void rebuildSysDictPickerContent() {
        if (!sysDictWindow) return;
        UiLang lang = currentLang();
        sysDictWindow.title = macui::nsFromUtf8(trUtf8(lang, StrId::DlgMacSysDictTitle));
        if (sysDictTitleLbl) sysDictTitleLbl.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::DlgMacSysDictTitle));
        if (sysDictSubLbl) sysDictSubLbl.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::DlgMacSysDictSub));
        if (sysDictSearchField) {
            sysDictSearchField.placeholderString = macui::nsFromUtf8(trUtf8(lang, StrId::DlgDictSearchCue));
            NSString* expected = macui::nsFromUtf8(sysDictSearchQuery);
            if (![sysDictSearchField.stringValue isEqualToString:expected]) {
                sysDictSearchField.stringValue = expected;
            }
        }
        if (sysDictIncludeAllBtn) sysDictIncludeAllBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::DlgMacSysDictIncludeAll));
        if (sysDictDoneBtn) sysDictDoneBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::Done));
        rebuildSysDictPickerListOnly();
    }

    void openSysDictPickerWindow() {
        ensureSysDictWindow();
        if (cachedInstalledSysDicts.empty()) {
            cachedInstalledSysDicts = listInstalledSystemDictionaries();
        } else {
            refreshDictDiscoveryAsync();
        }
        rebuildSysDictPickerContent();
        if (window && !sysDictWindow.isVisible) {
            NSRect parentF = window.frame;
            NSRect f = sysDictWindow.frame;
            f.origin.x = std::round(parentF.origin.x + (parentF.size.width - f.size.width) * 0.5);
            f.origin.y = std::round(parentF.origin.y + (parentF.size.height - f.size.height) * 0.5);
            [sysDictWindow setFrameOrigin:f.origin];
        }
        macui::applyWindowAppearanceForTheme(sysDictWindow, draft.theme);
        [sysDictWindow makeKeyAndOrderFront:nil];
    }
};

} // namespace hoverdict

@implementation HoverDictSettingsDelegate

- (NSArray<NSToolbarItemIdentifier>*)toolbarDefaultItemIdentifiers:(NSToolbar*)toolbar {
    (void)toolbar;
    return @[];
}

- (NSArray<NSToolbarItemIdentifier>*)toolbarAllowedItemIdentifiers:(NSToolbar*)toolbar {
    (void)toolbar;
    return @[];
}

// Standard macOS Source List NSTableViewDataSource / NSTableViewDelegate
// Order: 0=General, 1=Languages, 2=AI Setup, 3=Offline Dictionaries, 4=About
- (NSInteger)numberOfRowsInTableView:(NSTableView*)tableView {
    (void)tableView;
    return 5;
}

- (NSView*)tableView:(NSTableView*)tableView viewForTableColumn:(NSTableColumn*)tableColumn row:(NSInteger)row {
    (void)tableView; (void)tableColumn;
    static constexpr hoverdict::StrId kTabIds[5] = {
        hoverdict::StrId::SetTabGeneral,
        hoverdict::StrId::SetTabLanguages,
        hoverdict::StrId::SetTabAiSetup,
        hoverdict::StrId::SetTabDictionaries,
        hoverdict::StrId::SetTabAbout
    };
    NSArray<NSString*>* syms = @[ @"slider.horizontal.3", @"globe", @"sparkles", @"books.vertical", @"info.circle" ];

    NSTableCellView* cell = [[NSTableCellView alloc] initWithFrame:NSMakeRect(0, 0, 190, 28)];
    NSInteger idx = std::clamp<NSInteger>(row, 0, 4);
    hoverdict::UiLang lang = self.owner ? self.owner->currentLang() : hoverdict::UiLang::En;

    NSImageView* iv = [[NSImageView alloc] init];
    iv.image = hoverdict::macui::symbolImage(syms[idx], nil, 14.0);
    iv.translatesAutoresizingMaskIntoConstraints = NO;

    std::string labelStr = hoverdict::trUtf8(lang, kTabIds[idx]);
    if (idx == 4 && self.owner && (self.owner->updateSnap.updateAvailable || self.owner->updateSnap.readyToInstall)) {
        labelStr += " \xE2\x80\xA2";
    }
    NSTextField* tf = [NSTextField labelWithString:hoverdict::macui::nsFromUtf8(labelStr)];
    tf.font = hoverdict::macui::uiFont(13.0, NSFontWeightRegular);
    tf.textColor = [NSColor labelColor];
    tf.lineBreakMode = NSLineBreakByTruncatingTail;
    tf.translatesAutoresizingMaskIntoConstraints = NO;

    [cell addSubview:iv];
    [cell addSubview:tf];
    cell.imageView = iv;
    cell.textField = tf;

    [NSLayoutConstraint activateConstraints:@[
        [iv.leadingAnchor constraintEqualToAnchor:cell.leadingAnchor constant:2.0],
        [iv.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor],
        [iv.widthAnchor constraintEqualToConstant:18.0],
        [iv.heightAnchor constraintEqualToConstant:18.0],

        [tf.leadingAnchor constraintEqualToAnchor:iv.trailingAnchor constant:8.0],
        [tf.trailingAnchor constraintLessThanOrEqualToAnchor:cell.trailingAnchor constant:-4.0],
        [tf.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor],
    ]];
    return cell;
}

- (void)tableViewSelectionDidChange:(NSNotification*)notification {
    (void)notification;
    if (!self.owner || !self.owner->sidebarTable || self.owner->suppressingSidebarSelection) return;
    NSInteger sel = self.owner->sidebarTable.selectedRow;
    if (sel < 0 || sel > 4 || sel == self.owner->activeTab) return;
    if (self.owner->window) [self.owner->window makeFirstResponder:self.owner->sidebarTable];
    self.owner->captureCurrentTabInputs();
    self.owner->applyDraftIfChanged();
    self.owner->activeTab = static_cast<int>(sel);
    self.owner->presentActiveTab(false, false);
}

- (void)controlTextDidChange:(NSNotification*)notification {
    if (!self.owner) return;
    if (notification.object == self.owner->dictSearchField) {
        self.owner->dictSearchQuery = hoverdict::macui::utf8FromNs(self.owner->dictSearchField.stringValue);
        self.owner->rebuildDictCatalogListOnly();
    } else if (notification.object == self.owner->sysDictSearchField) {
        self.owner->sysDictSearchQuery = hoverdict::macui::utf8FromNs(self.owner->sysDictSearchField.stringValue);
        self.owner->rebuildSysDictPickerListOnly();
    }
}

// Commit text field edits immediately when editing ends (Return, Tab, or focus loss)
- (void)controlTextDidEndEditing:(NSNotification*)notification {
    if (!self.owner) return;
    if (notification.object == self.owner->dictSearchField ||
        notification.object == self.owner->sysDictSearchField) {
        return;
    }
    self.owner->captureCurrentTabInputs();
    self.owner->applyDraftIfChanged();
}

- (void)windowWillClose:(NSNotification*)notification {
    if (!self.owner) return;
    if (notification.object == self.owner->window) {
        self.owner->open = false;
        ++self.owner->aiTestGen;
        [self.owner->window makeFirstResponder:nil];
        self.owner->captureCurrentTabInputs();
        self.owner->applyDraftIfChanged();
        if (self.owner->aboutProgressBar) [self.owner->aboutProgressBar stopAnimation:nil];
        if (self.owner->dictTabProgressBar) [self.owner->dictTabProgressBar stopAnimation:nil];
        if (self.owner->dictActiveRowBar) [self.owner->dictActiveRowBar stopAnimation:nil];
        if (self.owner->updateMgr) self.owner->updateMgr->setObserver(nullptr);
        if (self.owner->modelLibWindow) {
            [self.owner->modelLibWindow makeFirstResponder:nil];
            [self.owner->modelLibWindow orderOut:nil];
        }
        if (self.owner->dictCatalogWindow) {
            [self.owner->dictCatalogWindow makeFirstResponder:nil];
            [self.owner->dictCatalogWindow orderOut:nil];
        }
        if (self.owner->sysDictWindow) {
            [self.owner->sysDictWindow makeFirstResponder:nil];
            [self.owner->sysDictWindow orderOut:nil];
        }
        if (self.owner->onClosed) self.owner->onClosed();
    } else if (notification.object == self.owner->modelLibWindow) {
        [self.owner->modelLibWindow makeFirstResponder:nil];
    } else if ([notification.object isKindOfClass:[NSWindow class]]) {
        [(NSWindow*)notification.object makeFirstResponder:nil];
    }
}

- (void)windowDidMiniaturize:(NSNotification*)notification {
    if ([notification.object isKindOfClass:[NSWindow class]]) {
        [(NSWindow*)notification.object makeFirstResponder:nil];
    }
}

- (void)onSwitchChanged:(id)sender {
    if (!self.owner) return;
    bool prevFast = self.owner->draft.ai.cloudFastPipeline;
    self.owner->captureCurrentTabInputs();
    self.owner->applyDraftIfChanged();
    if (sender == self.owner->cloudFastSw || self.owner->draft.ai.cloudFastPipeline != prevFast) {
        self.owner->rebuildActiveTab(false);
    }
}

- (void)onSelectProvider:(id)sender {
    if (!self.owner) return;
    NSInteger seg = -1;
    if ([sender isKindOfClass:[HoverDictRowClickView class]]) {
        seg = [(HoverDictRowClickView*)sender rowTag];
    } else if ([sender isKindOfClass:[NSButton class]]) {
        seg = [(NSButton*)sender tag];
    }
    if (seg < 0 || seg > 3) return;
    hoverdict::AiProvider p = static_cast<hoverdict::AiProvider>(seg);
    if (p == self.owner->draft.ai.effectiveProvider()) return;
    self.owner->closeVoicePopover();
    self.owner->stopVoicePreview();
    ++self.owner->aiTestGen;
    self.owner->captureCurrentTabInputs();
    self.owner->draft.ai.provider = hoverdict::aiProviderToString(p);
    self.owner->draft.ai.enabled = (p != hoverdict::AiProvider::Off);
    if (p == hoverdict::AiProvider::Off) {
        self.owner->draft.ai.mode = "off";
        self.owner->draft.ai.managedLlama.autoStart = false;
        self.owner->draft.ai.managedLlama.translateAutoStart = false;
    } else if (p == hoverdict::AiProvider::CloudApi) {
        self.owner->draft.ai.mode = "openai_api";
        self.owner->draft.ai.managedLlama.autoStart = false;
        self.owner->draft.ai.managedLlama.translateAutoStart = false;
        if (self.owner->draft.ai.cloudApiMode.empty()) {
            hoverdict::activateCloudProfile(self.owner->draft, hoverdict::inferCloudApiMode(self.owner->draft.ai));
        }
    } else if (p == hoverdict::AiProvider::ExternalLocal) {
        self.owner->draft.ai.managedLlama.autoStart = false;
        self.owner->draft.ai.managedLlama.translateAutoStart = false;
        self.owner->draft.ai.mode = self.owner->draft.ai.effectiveIsSplit() ? "local_split" : "local_vlm";
    } else {
        if (self.owner->draft.ai.mode == "off" || self.owner->draft.ai.mode == "openai_api") {
            self.owner->draft.ai.mode = "local_vlm";
        }
        hoverdict::applyIdealManagedLlamaDefaults(self.owner->draft.ai.managedLlama);
        self.owner->autoBindFromCachedModels("", false);
        self.owner->refreshInstalledModelsAsync("", true);
    }
    self.owner->applyDraftIfChanged();
    self.owner->rebuildActiveTab(false);
}

- (void)onVisionModelChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    if (idx < 0 || static_cast<size_t>(idx) >= self.owner->visionModels.size()) return;
    const auto* v = &self.owner->visionModels[static_cast<size_t>(idx)];
    const hoverdict::InstalledModel* tr = nullptr;
    if (self.owner->transModelPop) {
        NSInteger tIdx = self.owner->transModelPop.indexOfSelectedItem;
        if (tIdx > 0 && static_cast<size_t>(tIdx - 1) < self.owner->transModels.size()) {
            tr = &self.owner->transModels[static_cast<size_t>(tIdx - 1)];
        }
    }
    hoverdict::ModelManager::applyLocalModelSelection(self.owner->draft, v, tr);
    self.owner->applyDraftIfChanged();
}

- (void)onTransModelChanged:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->visionModelPop) return;
    [self onVisionModelChanged:self.owner->visionModelPop];
}

- (void)onOpenModelLibrary:(id)sender {
    (void)sender;
    if (!self.owner) return;
    self.owner->openModelLibraryWindow();
}

- (void)onCloseModelLibrary:(id)sender {
    (void)sender;
    if (self.owner && self.owner->modelLibWindow) {
        [self.owner->modelLibWindow makeFirstResponder:nil];
        [self.owner->modelLibWindow orderOut:nil];
    }
}

- (void)onTestConnection:(id)sender {
    (void)sender;
    if (!self.owner) return;
    self.owner->captureCurrentTabInputs();
    self.owner->applyDraftIfChanged();
    auto cfg = self.owner->draft;
    hoverdict::UiLang lang = self.owner->currentLang();
    std::string ep = cfg.ai.effectivePrimaryEndpoint();
    std::string md = cfg.ai.effectivePrimaryModel();
    std::string key = cfg.ai.effectivePrimaryApiKey();
    if (cfg.ai.effectiveProvider() == hoverdict::AiProvider::CloudApi &&
        hoverdict::inferCloudApiMode(cfg.ai) != hoverdict::CloudApiMode::Custom &&
        hoverdict::trimAscii(key).empty()) {
        self.owner->setAiTestStatus(
            hoverdict::MacSettingsWindow::Impl::AiTestState::Error,
            hoverdict::trUtf8(lang, hoverdict::StrId::SetStatusNeedApiKey));
        return;
    }
    const bool isExtProv = (cfg.ai.effectiveProvider() == hoverdict::AiProvider::ExternalLocal);
    const bool testExtSplit = isExtProv && cfg.ai.effectiveIsSplit();
    const bool testExtAsr = isExtProv && hoverdict::toLowerAscii(hoverdict::trimAscii(cfg.ai.externalAsrMode)) == "external";
    const bool testExtTts = isExtProv && hoverdict::toLowerAscii(hoverdict::trimAscii(cfg.ai.externalTtsMode)) == "external";
    bool testCloudFast = (cfg.ai.effectiveProvider() == hoverdict::AiProvider::CloudApi && cfg.ai.cloudFastPipeline);
    std::string cloudTrMd = testCloudFast ? hoverdict::trimAscii(cfg.ai.cloudTranslateModel) : std::string{};
    std::string cloudDecMd = testCloudFast ? hoverdict::trimAscii(cfg.ai.cloudDecisionModel) : std::string{};
    self.owner->setAiTestStatus(
        hoverdict::MacSettingsWindow::Impl::AiTestState::Testing,
        hoverdict::trUtf8(lang, isExtProv ? hoverdict::StrId::SetStatusTestingExt : hoverdict::StrId::SetStatusTestingCloud));

    const uint64_t reqGen = ++self.owner->aiTestGen;
    auto token = self.owner->aliveToken;
    auto* owner = self.owner;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::string msg;
        bool ok = hoverdict::AiClient::testConnection(ep, md, key, msg);
        if (ok && testExtSplit && token->load(std::memory_order_acquire)) {
            std::string trMsg;
            if (!hoverdict::AiClient::testConnection(cfg.ai.effectiveTranslateEndpoint(),
                                                     cfg.ai.effectiveTranslateModel(),
                                                     cfg.ai.effectiveTranslateApiKey(), trMsg)) {
                ok = false;
                msg = "Primary OK, split translator " + trMsg;
            } else {
                msg += " (split OK)";
            }
        }
        if (ok && testExtAsr && token->load(std::memory_order_acquire)) {
            std::string asrErr;
            if (!hoverdict::testExternalAsrConnection(cfg, asrErr)) {
                ok = false;
                msg = "Primary OK, ASR failed (" + asrErr + ")";
            } else {
                msg += " · ASR OK";
            }
        }
        if (ok && testExtTts && token->load(std::memory_order_acquire)) {
            hoverdict::TtsStreamResult ttsRes = hoverdict::synthesizeCloudTtsStream(
                hoverdict::TtsCloudConfig::fromAppConfig(cfg), "Hi", nullptr, nullptr, "-");
            if (!ttsRes.ok) {
                ok = false;
                msg = "Primary OK, TTS failed (" + ttsRes.error + ")";
            } else {
                msg += " · TTS OK";
            }
        }
        if (ok && !cloudTrMd.empty() && cloudTrMd != md && token->load(std::memory_order_acquire)) {
            std::string trMsg;
            if (!hoverdict::AiClient::testConnection(ep, cloudTrMd, key, trMsg)) {
                ok = false;
                msg = "Primary OK, translator " + trMsg;
            } else {
                msg += " · Translate OK";
            }
        }
        const bool distinctDec = !cloudDecMd.empty() &&
            (hoverdict::isGeminiDecisionsTarget(ep, cloudDecMd) ||
             hoverdict::isBailianDecisionsTarget(ep, cloudDecMd) ||
             (cloudDecMd != md && cloudDecMd != cloudTrMd));
        if (ok && distinctDec && token->load(std::memory_order_acquire)) {
            std::string decMsg;
            if (!hoverdict::testDecisionConnection(ep, cloudDecMd, key, decMsg)) {
                ok = false;
                msg = "Primary OK, decision " + decMsg;
            } else {
                msg += " · Decision OK";
            }
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!token->load(std::memory_order_acquire) || owner->aiTestGen != reqGen) return;
            owner->setAiTestStatus(
                ok ? hoverdict::MacSettingsWindow::Impl::AiTestState::Success
                   : hoverdict::MacSettingsWindow::Impl::AiTestState::Error,
                msg);
        });
    });
}

- (void)onAutoDetectExternal:(id)sender {
    (void)sender;
    if (!self.owner) return;
    hoverdict::UiLang lang = self.owner->currentLang();
    self.owner->setAiTestStatus(
        hoverdict::MacSettingsWindow::Impl::AiTestState::Testing,
        hoverdict::trUtf8(lang, hoverdict::StrId::SetStatusScanningExt));
    const uint64_t reqGen = ++self.owner->aiTestGen;
    auto token = self.owner->aliveToken;
    auto* owner = self.owner;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        auto det = hoverdict::LocalRuntimeManager::probeExternalServers();
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!token->load(std::memory_order_acquire) || owner->aiTestGen != reqGen) return;
            hoverdict::UiLang l = owner->currentLang();
            if (det.found) {
                owner->draft.ai.externalEndpoint = det.endpoint;
                if (!det.suggestedVlmModel.empty()) owner->draft.ai.externalModel = det.suggestedVlmModel;
                else if (!det.models.empty()) owner->draft.ai.externalModel = det.models[0];
                if (!det.suggestedAsrModel.empty() && hoverdict::trimAscii(owner->draft.ai.externalAsrModel).empty()) {
                    owner->draft.ai.externalAsrModel = det.suggestedAsrModel;
                }
                if (!det.suggestedTtsModel.empty() && hoverdict::trimAscii(owner->draft.ai.externalTtsModel).empty()) {
                    owner->draft.ai.externalTtsModel = det.suggestedTtsModel;
                }
                owner->applyDraftIfChanged();
                owner->rebuildActiveTab(false);
                owner->setAiTestStatus(
                    hoverdict::MacSettingsWindow::Impl::AiTestState::Success,
                    hoverdict::trFmtUtf8(l, hoverdict::StrId::SetStatusDetectedFmt,
                                         det.runtimeName + " (" + owner->draft.ai.externalModel + ")"));
            } else {
                owner->setAiTestStatus(
                    hoverdict::MacSettingsWindow::Impl::AiTestState::Error,
                    hoverdict::trUtf8(l, hoverdict::StrId::SetStatusNoExtFound));
            }
        });
    });
}

- (void)onExternalPreset:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    size_t idx = static_cast<size_t>([(NSButton*)sender tag]);
    const auto& pre = hoverdict::settings_ui::externalPresets();
    if (idx < pre.size()) {
        ++self.owner->aiTestGen;
        self.owner->captureCurrentTabInputs();
        hoverdict::settings_ui::applyExternalPreset(self.owner->draft.ai, pre[idx]);
        self.owner->applyDraftIfChanged();
        self.owner->rebuildActiveTab(false);
    }
}

- (void)onExtAsrModeChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    NSInteger seg = [(NSSegmentedControl*)sender selectedSegment];
    if (seg < 0 || seg > 1) return;
    ++self.owner->aiTestGen;
    self.owner->captureCurrentTabInputs();
    self.owner->draft.ai.externalAsrMode = (seg == 1) ? "external" : "builtin";
    self.owner->applyDraftIfChanged();
    self.owner->rebuildActiveTab(false);
}

- (void)onExtTtsModeChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    NSInteger seg = [(NSSegmentedControl*)sender selectedSegment];
    if (seg < 0 || seg > 2) return;
    self.owner->closeVoicePopover();
    self.owner->stopVoicePreview();
    ++self.owner->aiTestGen;
    self.owner->captureCurrentTabInputs();
    self.owner->draft.ai.externalTtsMode = (seg == 2) ? "external" : (seg == 1 ? "builtin" : "system");
    self.owner->tabDirty[1] = true;
    self.owner->applyDraftIfChanged();
    self.owner->rebuildActiveTab(false);
}

- (void)onCloudModeChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    NSInteger seg = [(NSSegmentedControl*)sender selectedSegment];
    if (seg < 0 || seg > 3) return;
    self.owner->closeVoicePopover();
    self.owner->stopVoicePreview();
    ++self.owner->aiTestGen;
    const hoverdict::CloudApiMode prevMode = hoverdict::inferCloudApiMode(self.owner->draft.ai);
    const hoverdict::CloudApiMode nextMode = static_cast<hoverdict::CloudApiMode>(seg);
    self.owner->captureCurrentTabInputs();
    hoverdict::switchCloudProfile(self.owner->draft, prevMode, nextMode);
    self.owner->tabDirty[1] = true;
    self.owner->applyDraftIfChanged();
    self.owner->rebuildActiveTab(false);
}

- (void)onGeminiTransModelChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    if (idx < 0) return;
    ++self.owner->aiTestGen;
    self.owner->captureCurrentTabInputs();
    const hoverdict::CloudApiMode cm = hoverdict::inferCloudApiMode(self.owner->draft.ai);
    hoverdict::applyOfficialCloudTranslateOption(self.owner->draft, cm, static_cast<int>(idx));
    hoverdict::stashCloudProfile(self.owner->draft, cm);
    self.owner->applyDraftIfChanged();
    self.owner->rebuildActiveTab(false);
}

- (void)onCloudPreset:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    size_t idx = static_cast<size_t>([(NSButton*)sender tag]);
    const auto& pre = hoverdict::settings_ui::cloudPresets();
    if (idx < pre.size()) {
        ++self.owner->aiTestGen;
        self.owner->captureCurrentTabInputs();
        hoverdict::settings_ui::applyCloudPreset(self.owner->draft.ai, pre[idx]);
        hoverdict::stashCloudProfile(self.owner->draft, hoverdict::CloudApiMode::Custom);
        self.owner->applyDraftIfChanged();
        self.owner->rebuildActiveTab(false);
    }
}

- (void)onOpenModelsFolder:(id)sender {
    (void)sender;
    if (self.owner && self.owner->modelMgr) {
        hoverdict::platform::openPathInFileManager(self.owner->modelMgr->modelsDirUtf8());
    }
}

- (void)onAddLocalGguf:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->modelMgr) return;
    hoverdict::UiLang lang = self.owner->currentLang();
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    panel.title = hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::BrowseTitleGguf));
    panel.canChooseFiles = YES;
    panel.canChooseDirectories = NO;
    panel.allowsMultipleSelection = NO;
    if ([panel runModal] == NSModalResponseOK && panel.URL) {
        std::string path = hoverdict::macui::utf8FromNs(panel.URL.path);
        std::string outId, outErr;
        const auto autoRole = hoverdict::isTtsModelName(path)
            ? hoverdict::ModelRole::TextToSpeech
            : (hoverdict::isSpeechModelName(path)
                ? hoverdict::ModelRole::SpeechRecognition
                : hoverdict::ModelRole::VisionAndTranslate);
        if (self.owner->modelMgr->addManualModel("", path, "", autoRole, false, outId, outErr)) {
            self.owner->setModelLibStatus(hoverdict::trUtf8(lang, hoverdict::StrId::SetFooterAddedManual));
            self.owner->refreshInstalledModelsAsync(outId, true, true);
        } else {
            self.owner->setModelLibStatus(hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadFailedFmt, outErr));
        }
    }
}

- (void)onLibSubtab:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    self.owner->libSubtab = static_cast<int>([(NSSegmentedControl*)sender selectedSegment]);
    self.owner->rebuildModelLibraryContent();
}

- (void)onCatalogFilterChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    self.owner->catalogFilter = static_cast<int>([(NSSegmentedControl*)sender selectedSegment]);
    self.owner->rebuildModelLibraryContent();
}

- (void)onHfMirrorChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    NSInteger seg = [(NSSegmentedControl*)sender selectedSegment];
    self.owner->draft.ai.hfMirrorUrl = (seg == 1) ? "https://hf-mirror.com" : "https://huggingface.co";
    self.owner->applyDraftIfChanged();
}

- (void)onDownloadOfficialModel:(id)sender {
    if (!self.owner || !self.owner->modelMgr || ![sender isKindOfClass:[NSButton class]]) return;
    size_t idx = static_cast<size_t>([(NSButton*)sender tag]);
    const auto& cat = hoverdict::getOfficialModelCatalog();
    if (idx >= cat.size()) return;

    auto token = self.owner->aliveToken;
    auto* owner = self.owner;
    owner->modelMgr->startDownloadOfficial(cat[idx], owner->draft.ai.hfMirrorUrl, owner->draft.ai.hfToken,
        [owner, token](const hoverdict::DownloadStateSnapshot& snap) {
            hoverdict::DownloadStateSnapshot copy = snap;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire)) return;
                hoverdict::UiLang lang = owner->currentLang();
                if (copy.active) {
                    int pct = copy.totalBytes > 0 ? static_cast<int>((copy.downloadedBytes * 100ULL) / copy.totalBytes) : 0;
                    std::string s = hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadingFmt, copy.displayName, std::to_string(pct));
                    owner->setModelLibStatus(s);
                    if (owner->dlProgressLbl) owner->dlProgressLbl.stringValue = hoverdict::macui::nsFromUtf8(s);
                } else if (copy.finished) {
                    owner->setModelLibStatus(copy.ok
                        ? hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadedModelFmt, copy.displayName)
                        : hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadFailedFmt, copy.error));
                    if (copy.ok) {
                        owner->refreshInstalledModelsAsync(copy.modelId, true, true);
                    } else {
                        owner->rebuildModelLibraryContent();
                        if (owner->activeTab == 2) owner->rebuildActiveTab(false);
                    }
                }
            });
        });
    owner->rebuildModelLibraryContent();
}

- (void)onCancelModelDownload:(id)sender {
    (void)sender;
    if (self.owner && self.owner->modelMgr) {
        self.owner->modelMgr->cancelDownload();
        self.owner->setModelLibStatus(hoverdict::trUtf8(self.owner->currentLang(), hoverdict::StrId::SetFooterDownloadCancelled));
        self.owner->rebuildModelLibraryContent();
    }
}

- (void)onDeleteInstalledModel:(id)sender {
    if (!self.owner || !self.owner->modelMgr || ![sender isKindOfClass:[NSButton class]]) return;
    size_t idx = static_cast<size_t>([(NSButton*)sender tag]);
    if (idx >= self.owner->installedModels.size()) return;
    const auto m = self.owner->installedModels[idx];
    hoverdict::UiLang lang = self.owner->currentLang();

    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::DlgDelTitle));
    alert.informativeText = hoverdict::macui::nsFromUtf8(
        hoverdict::trFmtUtf8(lang, hoverdict::StrId::DlgDelMsgFmt, m.displayName, hoverdict::formatBytesHuman(m.totalBytes)));
    [alert addButtonWithTitle:hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::DlgDelBtnFiles))];
    [alert addButtonWithTitle:hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::DlgDelBtnUnlink))];
    [alert addButtonWithTitle:hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::Cancel))];
    NSModalResponse resp = [alert runModal];
    if (resp == NSAlertThirdButtonReturn) return;

    const std::string prevVid = self.owner->modelMgr->matchActiveVisionId(self.owner->draft, self.owner->installedModels);
    const std::string prevTid = self.owner->modelMgr->matchActiveTranslateId(self.owner->draft, self.owner->installedModels);
    const bool affectedActive = (m.id == prevVid || m.id == prevTid ||
                                 m.id == self.owner->draft.ai.activeVisionModelId ||
                                 m.id == self.owner->draft.ai.activeTranslateModelId);

    bool delFiles = (resp == NSAlertFirstButtonReturn);
    auto token = self.owner->aliveToken;
    auto* owner = self.owner;
    hoverdict::ModelManager* mgr = owner->modelMgr;
    auto beforeDel = owner->onBeforeDelete;
    owner->setModelLibStatus(hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterRemovingFmt, m.displayName));
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (beforeDel) beforeDel(m);
        uint64_t freed = 0;
        std::string err;
        bool ok = mgr->deleteModel(m.id, delFiles, &freed, err);
        std::vector<hoverdict::InstalledModel> scanned;
        if (ok) scanned = mgr->scanInstalledModels();
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!token->load(std::memory_order_acquire)) return;
            hoverdict::UiLang curLang = owner->currentLang();
            if (ok) {
                owner->applyScannedModels(std::move(scanned));
                owner->tabDirty[1] = true;
                owner->tabDirty[2] = true;
                bool clearedAuxiliary = false;
                if (m.id == owner->draft.ai.activeSpeechModelId) {
                    owner->draft.ai.activeSpeechModelId.clear();
                    clearedAuxiliary = true;
                }
                if (m.id == owner->draft.ai.activeTtsModelId) {
                    owner->draft.ai.activeTtsModelId.clear();
                    clearedAuxiliary = true;
                }
                if (affectedActive && owner->draft.ai.effectiveProvider() == hoverdict::AiProvider::BuiltinLocal) {
                    const hoverdict::InstalledModel* nextV = nullptr;
                    const hoverdict::InstalledModel* nextT = nullptr;
                    for (const auto& im : owner->visionModels) {
                        if (im.id == prevVid && im.id != m.id) { nextV = &im; break; }
                    }
                    if (!nextV && !owner->visionModels.empty()) nextV = &owner->visionModels[0];
                    if (!prevTid.empty() && prevTid != m.id) {
                        for (const auto& im : owner->transModels) {
                            if (im.id == prevTid) { nextT = &im; break; }
                        }
                    }
                    hoverdict::ModelManager::applyLocalModelSelection(owner->draft, nextV, nextT);
                    owner->applyDraftIfChanged(true);
                } else if (clearedAuxiliary) {
                    owner->applyDraftIfChanged(true);
                }
                owner->setModelLibStatus(delFiles
                    ? hoverdict::trFmtUtf8(curLang, hoverdict::StrId::SetFooterDeletedFreedFmt, m.displayName, hoverdict::formatBytesHuman(freed))
                    : hoverdict::trFmtUtf8(curLang, hoverdict::StrId::SetFooterRemovedFromLibFmt, m.displayName));
                owner->rebuildModelLibraryContent();
                if (owner->activeTab == 2) owner->rebuildActiveTab(false);
            } else {
                owner->setModelLibStatus(hoverdict::trFmtUtf8(curLang, hoverdict::StrId::SetFooterDeleteFailedFmt, err));
            }
        });
    });
}

- (void)onHfSearch:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->hfQueryTf) return;
    std::string raw = hoverdict::trimAscii(hoverdict::macui::utf8FromNs(self.owner->hfQueryTf.stringValue));
    self.owner->hfQueryDraft = raw;
    if (raw.empty()) return;

    std::string repoOrQuery, quantHint;
    hoverdict::parseMarketInput(raw, repoOrQuery, quantHint);
    std::string mirror = self.owner->draft.ai.hfMirrorUrl;
    std::string hfTok = self.owner->draft.ai.hfToken;
    auto token = self.owner->aliveToken;
    auto* owner = self.owner;
    owner->hfLastStatus = hoverdict::trUtf8(owner->currentLang(), hoverdict::StrId::SetMarketSearching);
    if (owner->hfStatusLbl) {
        owner->hfStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(owner->hfLastStatus);
    }

    if (repoOrQuery.find('/') != std::string::npos) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            auto insp = hoverdict::ModelManager::inspectMarketRepo(repoOrQuery, quantHint, mirror, hfTok);
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire)) return;
                owner->hfHits.clear();
                owner->hfInspect = std::move(insp);
                hoverdict::UiLang lang = owner->currentLang();
                owner->hfLastStatus = owner->hfInspect.ok
                    ? hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetMarketFoundQuantsFmt, std::to_string(owner->hfInspect.modelFiles.size()))
                    : owner->hfInspect.error;
                owner->rebuildModelLibraryContent();
            });
        });
    } else {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            std::vector<hoverdict::MarketSearchHit> hits;
            std::string err;
            bool ok = hoverdict::ModelManager::searchMarketRepos(repoOrQuery, mirror, hfTok, hits, err);
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire)) return;
                owner->hfInspect = {};
                owner->hfHits = std::move(hits);
                hoverdict::UiLang lang = owner->currentLang();
                owner->hfLastStatus = ok
                    ? hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetMarketFoundReposFmt, std::to_string(owner->hfHits.size()))
                    : err;
                owner->rebuildModelLibraryContent();
            });
        });
    }
}

- (void)onHfInspectHit:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    size_t idx = static_cast<size_t>([(NSButton*)sender tag]);
    if (idx >= self.owner->hfHits.size()) return;
    std::string repoId = self.owner->hfHits[idx].repoId;
    std::string mirror = self.owner->draft.ai.hfMirrorUrl;
    std::string hfTok = self.owner->draft.ai.hfToken;
    auto token = self.owner->aliveToken;
    auto* owner = self.owner;
    owner->hfLastStatus = hoverdict::trFmtUtf8(owner->currentLang(), hoverdict::StrId::SetMarketFetchingFilesFmt, repoId);
    if (owner->hfStatusLbl) {
        owner->hfStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(owner->hfLastStatus);
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        auto insp = hoverdict::ModelManager::inspectMarketRepo(repoId, "", mirror, hfTok);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!token->load(std::memory_order_acquire)) return;
            owner->hfInspect = std::move(insp);
            hoverdict::UiLang lang = owner->currentLang();
            owner->hfLastStatus = owner->hfInspect.ok
                ? hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetMarketFoundQuantsFmt, std::to_string(owner->hfInspect.modelFiles.size()))
                : owner->hfInspect.error;
            owner->rebuildModelLibraryContent();
        });
    });
}

- (void)onHfDownload:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->modelMgr || !self.owner->hfInspect.ok || !self.owner->hfQuantPop) return;
    NSInteger qIdx = self.owner->hfQuantPop.indexOfSelectedItem;
    if (qIdx < 0 || static_cast<size_t>(qIdx) >= self.owner->hfInspect.modelFiles.size()) return;
    const auto& mf = self.owner->hfInspect.modelFiles[static_cast<size_t>(qIdx)];

    // Automatically include the best vision projector (mmproj) when the repo provides one,
    // and automatically select dedicated MT prompt mode when appropriate.
    std::string mmproj;
    uint64_t expBytes = mf.sizeBytes;
    if (!self.owner->hfInspect.mmprojFiles.empty()) {
        size_t mmIdx = static_cast<size_t>(std::clamp<int>(
            self.owner->hfInspect.defaultMmprojIdx, 0,
            static_cast<int>(self.owner->hfInspect.mmprojFiles.size()) - 1));
        const auto& mm = self.owner->hfInspect.mmprojFiles[mmIdx];
        mmproj = mm.filename;
        expBytes += mm.sizeBytes;
    }
    const bool isMt = self.owner->hfInspect.suggestedDedicatedMt;
    const std::string roleHint = self.owner->hfInspect.repoId + " " + mf.filename;
    const auto role = hoverdict::isTtsModelName(roleHint)
        ? hoverdict::ModelRole::TextToSpeech
        : (hoverdict::isSpeechModelName(roleHint)
            ? hoverdict::ModelRole::SpeechRecognition
            : (mmproj.empty() ? hoverdict::ModelRole::TranslatorOnly : hoverdict::ModelRole::VisionAndTranslate));

    auto token = self.owner->aliveToken;
    auto* owner = self.owner;
    owner->modelMgr->startDownloadCustom(
        owner->hfInspect.repoId, owner->hfInspect.repoId, mf.filename, mmproj, expBytes, role, isMt,
        owner->draft.ai.hfMirrorUrl, owner->draft.ai.hfToken,
        [owner, token](const hoverdict::DownloadStateSnapshot& snap) {
            hoverdict::DownloadStateSnapshot copy = snap;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire)) return;
                hoverdict::UiLang lang = owner->currentLang();
                if (copy.active) {
                    int pct = copy.totalBytes > 0 ? static_cast<int>((copy.downloadedBytes * 100ULL) / copy.totalBytes) : 0;
                    std::string s = hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadingFmt, copy.displayName, std::to_string(pct));
                    owner->setModelLibStatus(s);
                    if (owner->dlProgressLbl) owner->dlProgressLbl.stringValue = hoverdict::macui::nsFromUtf8(s);
                } else if (copy.finished) {
                    owner->setModelLibStatus(copy.ok
                        ? hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadedModelFmt, copy.displayName)
                        : hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadFailedFmt, copy.error));
                    if (copy.ok) {
                        owner->refreshInstalledModelsAsync(copy.modelId, true, true);
                    } else {
                        owner->rebuildModelLibraryContent();
                        if (owner->activeTab == 2) owner->rebuildActiveTab(false);
                    }
                }
            });
        });
    owner->rebuildModelLibraryContent();
}

- (void)onTrackpadGestureChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger tag = [(NSPopUpButton*)sender selectedTag];
    self.owner->draft.trackpadLookupGesture =
        hoverdict::touchpadLookupModeToString(static_cast<hoverdict::TouchpadLookupMode>(tag));
    self.owner->applyDraftIfChanged();
}

- (void)onShortcutChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    const auto& pre = hoverdict::macHoldPresets();
    if (idx >= 0 && static_cast<size_t>(idx) < pre.size()) {
        self.owner->draft.shortcutVks = pre[static_cast<size_t>(idx)].vks;
        self.owner->draft.prefetchMode = "auto";
        self.owner->applyDraftIfChanged();
    }
}

- (void)onParaDragChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    const auto& pre = hoverdict::macDragPresets();
    if (idx >= 0 && static_cast<size_t>(idx) < pre.size()) {
        self.owner->draft.paragraphDragVks = pre[static_cast<size_t>(idx)].vks;
        self.owner->applyDraftIfChanged();
    }
}

- (void)onParaShortcutChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    const auto& pre = hoverdict::macSnipPresets();
    if (idx >= 0 && static_cast<size_t>(idx) < pre.size()) {
        self.owner->draft.paragraphShortcutVks = pre[static_cast<size_t>(idx)].vks;
        self.owner->applyDraftIfChanged();
    }
}

- (void)onCaptionShortcutChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    const auto& pre = hoverdict::macCaptionPresets();
    if (idx >= 0 && static_cast<size_t>(idx) < pre.size()) {
        self.owner->draft.captionShortcutVks = pre[static_cast<size_t>(idx)].vks;
        self.owner->applyDraftIfChanged();
    }
}

- (void)onSpeechModelChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    if (idx <= 0) {
        self.owner->draft.ai.activeSpeechModelId.clear();
    } else if (static_cast<size_t>(idx - 1) < self.owner->speechModels.size()) {
        self.owner->draft.ai.activeSpeechModelId = self.owner->speechModels[static_cast<size_t>(idx - 1)].id;
    }
    self.owner->applyDraftIfChanged();
}

- (void)onTtsModelChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    self.owner->closeVoicePopover();
    self.owner->stopVoicePreview();
    if (idx <= 0) {
        self.owner->draft.ai.activeTtsModelId.clear();
    } else if (static_cast<size_t>(idx - 1) < self.owner->ttsModels.size()) {
        self.owner->draft.ai.activeTtsModelId = self.owner->ttsModels[static_cast<size_t>(idx - 1)].id;
    }
    self.owner->tabDirty[1] = true;
    self.owner->applyDraftIfChanged();
    self.owner->rebuildActiveTab(false);
}

- (void)onThemeChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    NSInteger seg = [(NSSegmentedControl*)sender selectedSegment];
    self.owner->draft.theme = (seg == 1) ? "dark" : ((seg == 2) ? "light" : "auto");
    hoverdict::macui::applyWindowAppearanceForTheme(self.owner->window, self.owner->draft.theme);
    if (self.owner->modelLibWindow) {
        hoverdict::macui::applyWindowAppearanceForTheme(self.owner->modelLibWindow, self.owner->draft.theme);
    }
    if (self.owner->dictCatalogWindow) {
        hoverdict::macui::applyWindowAppearanceForTheme(self.owner->dictCatalogWindow, self.owner->draft.theme);
    }
    if (self.owner->sysDictWindow) {
        hoverdict::macui::applyWindowAppearanceForTheme(self.owner->sysDictWindow, self.owner->draft.theme);
    }
    self.owner->applyDraftIfChanged();
}

- (void)onCapTransFontChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    NSInteger seg = [(NSSegmentedControl*)sender selectedSegment];
    self.owner->draft.captionTransFontColor = (seg == 1) ? "yellow" : ((seg == 2) ? "cyan" : ((seg == 3) ? "green" : "white"));
    self.owner->applyDraftIfChanged();
}

- (void)onCapTransBgChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    NSInteger seg = [(NSSegmentedControl*)sender selectedSegment];
    self.owner->draft.captionTransBgStyle = (seg == 1) ? "pill" : ((seg == 2) ? "shadow" : "outline");
    self.owner->applyDraftIfChanged();
}

- (void)onUiLangChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    const auto& pre = hoverdict::uiLanguagePresets();
    if (idx >= 0 && static_cast<size_t>(idx) < pre.size()) {
        self.owner->captureCurrentTabInputs();
        self.owner->draft.uiLanguage = pre[static_cast<size_t>(idx)].code;
        self.owner->applyDraftIfChanged();
        self.owner->invalidateAllTabs();
        self.owner->presentActiveTab(true, false);
    }
}

- (void)onTargetLangChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    const auto& pre = hoverdict::targetLanguagePresets();
    if (idx >= 0 && static_cast<size_t>(idx) < pre.size()) {
        self.owner->draft.targetLanguage = pre[static_cast<size_t>(idx)].value;
        self.owner->activeDemoLangCode.clear();
        self.owner->applyDraftIfChanged();
    }
}

- (void)onSourceLangToggle:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    NSButton* cb = (NSButton*)sender;
    const auto& pre = hoverdict::sourceLanguagePresets();
    if (cb.tag < 0 || static_cast<size_t>(cb.tag) >= pre.size()) return;
    std::string code = pre[static_cast<size_t>(cb.tag)].code;
    auto& list = self.owner->draft.sourceLanguages;
    bool needRebuild = false;
    if (cb.state == NSControlStateValueOn) {
        if (std::find(list.begin(), list.end(), code) == list.end()) list.push_back(code);
    } else {
        list.erase(std::remove(list.begin(), list.end(), code), list.end());
        if (list.empty()) {
            list.push_back("en");
            needRebuild = true;
        }
    }
    self.owner->applyDraftIfChanged();
    if (needRebuild) self.owner->rebuildActiveTab(false);
}

- (void)onAccentChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    self.owner->draft.ttsAccent = ([(NSSegmentedControl*)sender selectedSegment] == 1) ? "uk" : "us";
    self.owner->applyDraftIfChanged();
}

- (void)onTtsProviderChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    self.owner->closeVoicePopover();
    self.owner->stopVoicePreview();
    self.owner->captureCurrentTabInputs();
    self.owner->draft.ttsProvider = ([(NSSegmentedControl*)sender selectedSegment] == 1) ? "cloud" : "system";
    self.owner->tabDirty[1] = true;
    self.owner->applyDraftIfChanged();
    self.owner->rebuildActiveTab(false);
}

- (void)onOpenVoicePopover:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSView class]]) return;
    self.owner->openVoicePopoverAnchoredTo((NSView*)sender);
}

- (void)onVoiceDemoLangChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    if (idx >= 0 && static_cast<size_t>(idx) < self.owner->voicePopoverDemos.size()) {
        self.owner->activeDemoLangCode = self.owner->voicePopoverDemos[static_cast<size_t>(idx)].langCode;
        if (self.owner->previewPlaying || self.owner->previewLoading) {
            const std::string replayId = self.owner->previewVoiceId;
            self.owner->stopVoicePreview();
            self.owner->toggleVoicePreview(replayId, true);
        }
    }
}

- (void)onVoicePreviewCurrent:(id)sender {
    (void)sender;
    if (!self.owner) return;
    self.owner->toggleVoicePreview("", false);
}

- (void)onVoicePopoverSelectRow:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[HoverDictRowClickView class]]) return;
    NSInteger idx = [(HoverDictRowClickView*)sender rowTag];
    if (idx < 0 || static_cast<size_t>(idx) >= self.owner->voicePopoverOptions.size()) return;
    const auto plat = self.owner->activeVoicePlatform();
    const std::string voiceId = self.owner->voicePopoverOptions[static_cast<size_t>(idx)].id;
    hoverdict::setConfiguredTtsVoice(self.owner->draft, plat, voiceId);
    self.owner->closeVoicePopover();
    self.owner->tabDirty[1] = true;
    self.owner->tabDirty[2] = true;
    self.owner->applyDraftIfChanged();
    self.owner->rebuildActiveTab(false);
}

- (void)onVoicePopoverPlayRow:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    NSInteger idx = [(NSButton*)sender tag];
    if (idx < 0 || static_cast<size_t>(idx) >= self.owner->voicePopoverOptions.size()) return;
    const std::string voiceId = self.owner->voicePopoverOptions[static_cast<size_t>(idx)].id;
    self.owner->toggleVoicePreview(voiceId, true);
}

- (void)onTtsSpeedChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    const auto& presets = hoverdict::ttsSpeedPresets();
    if (idx < 0 || static_cast<size_t>(idx) >= presets.size()) return;
    self.owner->stopVoicePreview();
    hoverdict::setConfiguredTtsSpeed(self.owner->draft, self.owner->activeVoicePlatform(),
                                     presets[static_cast<size_t>(idx)]);
    self.owner->tabDirty[1] = true;
    self.owner->tabDirty[2] = true;
    self.owner->applyDraftIfChanged();
}

- (void)onTtsPitchChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    NSInteger seg = [(NSSegmentedControl*)sender selectedSegment];
    const auto& presets = hoverdict::ttsPitchPresets();
    if (seg < 0 || static_cast<size_t>(seg) >= presets.size()) return;
    self.owner->stopVoicePreview();
    hoverdict::setConfiguredTtsPitch(self.owner->draft, self.owner->activeVoicePlatform(),
                                     presets[static_cast<size_t>(seg)]);
    self.owner->tabDirty[1] = true;
    self.owner->tabDirty[2] = true;
    self.owner->applyDraftIfChanged();
}

- (void)onTtsStyleChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    const auto& presets = hoverdict::ttsStylePresets();
    if (idx < 0 || static_cast<size_t>(idx) >= presets.size()) return;
    self.owner->stopVoicePreview();
    hoverdict::setConfiguredTtsStyle(self.owner->draft, self.owner->activeVoicePlatform(),
                                     presets[static_cast<size_t>(idx)]);
    self.owner->tabDirty[1] = true;
    self.owner->tabDirty[2] = true;
    self.owner->applyDraftIfChanged();
}

- (void)onOpenSetupGuide:(id)sender {
    (void)sender;
    if (self.owner && self.owner->onOpenOnboarding) self.owner->onOpenOnboarding();
}

- (void)onDictMatchModeChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    NSInteger seg = [(NSSegmentedControl*)sender selectedSegment];
    self.owner->draft.dictMatchMode = (seg == 0) ? "first" : "all";
    self.owner->applyDraftIfChanged();
}

- (void)onAddDictFile:(id)sender {
    (void)sender;
    if (!self.owner) return;
    hoverdict::UiLang lang = self.owner->currentLang();
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    panel.title = hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::BrowseTitleDict));
    panel.canChooseFiles = YES;
    panel.canChooseDirectories = NO;
    panel.allowsMultipleSelection = YES;
    if ([panel runModal] == NSModalResponseOK) {
        self.owner->captureCurrentTabInputs();
        std::string lastAdded;
        for (NSURL* u in panel.URLs) {
            std::string p = hoverdict::toStoredPathUtf8(hoverdict::utf8ToWide(hoverdict::macui::utf8FromNs(u.path)));
            if (!p.empty() && std::find(self.owner->draft.dictionaries.begin(),
                                        self.owner->draft.dictionaries.end(), p) == self.owner->draft.dictionaries.end()) {
                self.owner->draft.dictionaries.push_back(p);
                lastAdded = p;
            }
        }
        self.owner->syncUseSystemDictionaryFlag();
        self.owner->applyDraftIfChanged();
        self.owner->tabDirty[3] = true;
        if (self.owner->activeTab == 3) self.owner->presentActiveTab(false, false);
        if (!lastAdded.empty() && self.owner->dictCatalogStatusLbl) {
            self.owner->dictCatalogStatusLbl.stringValue = hoverdict::macui::nsFromUtf8("\xE2\x9C\x93 " + lastAdded);
            self.owner->dictCatalogStatusLbl.textColor = [NSColor systemGreenColor];
        }
        if (self.owner->dictCatalogWindow && self.owner->dictCatalogWindow.isVisible) {
            self.owner->rebuildDictCatalogListOnly();
        }
        self.owner->refreshDictDiscoveryAsync();
    }
}

- (void)onRemoveDictAtRow:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    NSInteger idx = [(NSButton*)sender tag];
    auto eff = self.owner->effectiveDictPriorityList();
    if (idx >= 0 && static_cast<size_t>(idx) < eff.size()) {
        eff.erase(eff.begin() + idx);
        self.owner->draft.dictionaries = std::move(eff);
        self.owner->syncUseSystemDictionaryFlag();
        self.owner->applyDraftIfChanged();
        self.owner->tabDirty[3] = true;
        if (self.owner->activeTab == 3) self.owner->presentActiveTab(false, false);
        if (self.owner->dictCatalogWindow && self.owner->dictCatalogWindow.isVisible) {
            self.owner->rebuildDictCatalogListOnly();
        }
        if (self.owner->sysDictWindow && self.owner->sysDictWindow.isVisible) {
            self.owner->rebuildSysDictPickerListOnly();
        }
    }
}

- (void)onMoveDictUpAtRow:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    NSInteger idx = [(NSButton*)sender tag];
    auto eff = self.owner->effectiveDictPriorityList();
    if (idx > 0 && static_cast<size_t>(idx) < eff.size()) {
        std::swap(eff[static_cast<size_t>(idx)], eff[static_cast<size_t>(idx - 1)]);
        self.owner->draft.dictionaries = std::move(eff);
        self.owner->syncUseSystemDictionaryFlag();
        self.owner->applyDraftIfChanged();
        self.owner->tabDirty[3] = true;
        if (self.owner->activeTab == 3) self.owner->presentActiveTab(false, false);
    }
}

- (void)onMoveDictDownAtRow:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    NSInteger idx = [(NSButton*)sender tag];
    auto eff = self.owner->effectiveDictPriorityList();
    if (idx >= 0 && static_cast<size_t>(idx + 1) < eff.size()) {
        std::swap(eff[static_cast<size_t>(idx)], eff[static_cast<size_t>(idx + 1)]);
        self.owner->draft.dictionaries = std::move(eff);
        self.owner->syncUseSystemDictionaryFlag();
        self.owner->applyDraftIfChanged();
        self.owner->tabDirty[3] = true;
        if (self.owner->activeTab == 3) self.owner->presentActiveTab(false, false);
    }
}

- (void)onOpenDictCatalog:(id)sender {
    (void)sender;
    if (self.owner) self.owner->openDictCatalogWindow();
}

- (void)onCloseDictCatalog:(id)sender {
    (void)sender;
    if (self.owner && self.owner->dictCatalogWindow) {
        [self.owner->dictCatalogWindow makeFirstResponder:nil];
        [self.owner->dictCatalogWindow orderOut:nil];
    }
}

- (void)onDictCatalogSourceChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    if (idx >= 0 && static_cast<size_t>(idx) < self.owner->dictSourceLangCodes.size()) {
        self.owner->dictSourceFilter = self.owner->dictSourceLangCodes[static_cast<size_t>(idx)];
        self.owner->rebuildDictCatalogListOnly();
    }
}

- (void)onDictCatalogTargetChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    if (idx >= 0 && static_cast<size_t>(idx) < self.owner->dictTargetLangCodes.size()) {
        self.owner->dictTargetFilter = self.owner->dictTargetLangCodes[static_cast<size_t>(idx)];
        self.owner->rebuildDictCatalogListOnly();
    }
}

- (void)onSwapDictCatalogLangs:(id)sender {
    (void)sender;
    if (!self.owner) return;
    std::swap(self.owner->dictSourceFilter, self.owner->dictTargetFilter);
    self.owner->populateDictLanguagePopups();
    self.owner->rebuildDictCatalogListOnly();
}

- (void)onResetDictCatalogFilters:(id)sender {
    (void)sender;
    if (!self.owner) return;
    self.owner->dictSourceFilter.clear();
    self.owner->dictTargetFilter.clear();
    self.owner->dictSearchQuery.clear();
    if (self.owner->dictSearchField) self.owner->dictSearchField.stringValue = @"";
    self.owner->populateDictLanguagePopups();
    self.owner->rebuildDictCatalogListOnly();
}

- (void)onDownloadCatalogDict:(id)sender {
    if (!self.owner || !self.owner->dictDl || ![sender isKindOfClass:[NSButton class]]) return;
    if (self.owner->dictDl->isDownloading()) return;
    size_t idx = static_cast<size_t>([(NSButton*)sender tag]);
    if (idx >= self.owner->dictFilteredCatalog.size()) return;
    const auto spec = self.owner->dictFilteredCatalog[idx];

    if (self.owner->dictDl->startDownload(spec)) {
        hoverdict::UiLang lang = self.owner->currentLang();
        std::string st = hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadingFmt, spec.displayName, "0");
        if (self.owner->dictCatalogStatusLbl) {
            self.owner->dictCatalogStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(st);
            self.owner->dictCatalogStatusLbl.textColor = [NSColor controlAccentColor];
        }
        self.owner->tabDirty[3] = true;
        if (self.owner->activeTab == 3) self.owner->presentActiveTab(false, false);
        if (self.owner->dictCatalogWindow && self.owner->dictCatalogWindow.isVisible) {
            self.owner->rebuildDictCatalogListOnly();
        }
    }
}

- (void)onCancelDictDownload:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->dictDl) return;
    self.owner->dictDl->cancelDownload();
    self.owner->tabDirty[3] = true;
    if (self.owner->activeTab == 3) self.owner->presentActiveTab(false, false);
    if (self.owner->dictCatalogWindow && self.owner->dictCatalogWindow.isVisible) {
        self.owner->rebuildDictCatalogListOnly();
    }
}

- (void)onOpenSysDictPicker:(id)sender {
    (void)sender;
    if (self.owner) self.owner->openSysDictPickerWindow();
}

- (void)onCloseSysDictPicker:(id)sender {
    (void)sender;
    if (self.owner && self.owner->sysDictWindow) {
        [self.owner->sysDictWindow makeFirstResponder:nil];
        [self.owner->sysDictWindow orderOut:nil];
    }
}

- (void)onIncludeSysDictAtRow:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    size_t idx = static_cast<size_t>([(NSButton*)sender tag]);
    if (idx >= self.owner->filteredSysDicts.size()) return;
    const std::string tok = self.owner->filteredSysDicts[idx].token;
    if (std::find(self.owner->draft.dictionaries.begin(), self.owner->draft.dictionaries.end(), tok) ==
        self.owner->draft.dictionaries.end()) {
        self.owner->draft.dictionaries.push_back(tok);
        self.owner->syncUseSystemDictionaryFlag();
        self.owner->applyDraftIfChanged();
        self.owner->tabDirty[3] = true;
        if (self.owner->activeTab == 3) self.owner->presentActiveTab(false, false);
        self.owner->rebuildSysDictPickerListOnly();
    }
}

- (void)onRemoveSysDictAtRow:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    size_t idx = static_cast<size_t>([(NSButton*)sender tag]);
    if (idx >= self.owner->filteredSysDicts.size()) return;
    const std::string tok = self.owner->filteredSysDicts[idx].token;
    auto& list = self.owner->draft.dictionaries;
    auto it = std::find(list.begin(), list.end(), tok);
    if (it != list.end()) {
        list.erase(it);
        self.owner->syncUseSystemDictionaryFlag();
        self.owner->applyDraftIfChanged();
        self.owner->tabDirty[3] = true;
        if (self.owner->activeTab == 3) self.owner->presentActiveTab(false, false);
        self.owner->rebuildSysDictPickerListOnly();
    }
}

- (void)onIncludeAllActiveSysDicts:(id)sender {
    (void)sender;
    if (!self.owner) return;
    bool addedAny = false;
    for (const auto& info : self.owner->cachedInstalledSysDicts) {
        if (!info.activeInOs) continue;
        if (std::find(self.owner->draft.dictionaries.begin(), self.owner->draft.dictionaries.end(), info.token) ==
            self.owner->draft.dictionaries.end()) {
            self.owner->draft.dictionaries.push_back(info.token);
            addedAny = true;
        }
    }
    if (addedAny) {
        self.owner->syncUseSystemDictionaryFlag();
        self.owner->applyDraftIfChanged();
        self.owner->tabDirty[3] = true;
        if (self.owner->activeTab == 3) self.owner->presentActiveTab(false, false);
        self.owner->rebuildSysDictPickerListOnly();
    }
}

- (void)onCheckUpdates:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->updateMgr || self.owner->updateMgr->isBusy()) return;
    self.owner->updateMgr->checkForUpdatesAsync(false);
    self.owner->updateSnap = self.owner->updateMgr->snapshot();
    self.owner->rebuildActiveTab(false);
}

- (void)onDownloadUpdate:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->updateMgr || self.owner->updateMgr->isBusy()) return;
    self.owner->updateMgr->startDownloadAndStageUpdate();
    self.owner->updateSnap = self.owner->updateMgr->snapshot();
    self.owner->rebuildActiveTab(false);
}

- (void)onCancelUpdate:(id)sender {
    (void)sender;
    if (self.owner && self.owner->updateMgr) self.owner->updateMgr->cancelActive();
}

- (void)onRestartApplyUpdate:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->onApplyUpdateAndRestart) return;
    self.owner->open = false;
    auto cb = self.owner->onApplyUpdateAndRestart;
    if (self.owner->window) [self.owner->window orderOut:nil];
    cb();
}

- (void)onOpenReleasesPage:(id)sender {
    (void)sender;
    if (!self.owner) return;
    std::string url = !self.owner->updateSnap.releaseUrl.empty()
        ? self.owner->updateSnap.releaseUrl
        : hoverdict::appVersionInfo().releasesPageUrl;
    hoverdict::platform::openUrlInBrowser(url);
}

@end

namespace hoverdict {

MacSettingsWindow::MacSettingsWindow() : impl_(std::make_unique<Impl>()) {}
MacSettingsWindow::~MacSettingsWindow() { close(); }

void MacSettingsWindow::show(const AppConfig& currentCfg,
                             ModelManager* modelMgr,
                             ApplyCallback onApply,
                             BeforeDeleteModelCallback onBeforeDelete,
                             DictDownloader* dictDownloader,
                             OpenOnboardingCallback onOpenOnboarding,
                             UpdateManager* updateMgr,
                             ApplyUpdateRestartCallback onApplyUpdateAndRestart,
                             int initialTab) {
    @autoreleasepool {
        AppConfig normCfg = currentCfg;
        normalizeSystemDictionariesInConfig(normCfg);
        syncCloudProfilesOnLoad(normCfg);
        const bool cfgChanged = !impl_->hasShownOnce || !(normCfg == impl_->draft);
        impl_->draft = normCfg;
        impl_->lastApplied = currentCfg;
        if (!(normCfg == currentCfg)) {
            impl_->lastApplied = normCfg;
        }
        if (impl_->dictDl && impl_->dictDl != dictDownloader && impl_->dictObsToken != 0) {
            impl_->dictDl->removeProgressObserver(impl_->dictObsToken);
            impl_->dictObsToken = 0;
        }
        impl_->modelMgr = modelMgr;
        impl_->dictDl = dictDownloader;
        impl_->updateMgr = updateMgr;
        impl_->onApply = std::move(onApply);
        impl_->onBeforeDelete = std::move(onBeforeDelete);
        impl_->onOpenOnboarding = std::move(onOpenOnboarding);
        impl_->onApplyUpdateAndRestart = std::move(onApplyUpdateAndRestart);

        UpdateSnapshot nextSnap;
        if (updateMgr) {
            nextSnap = updateMgr->snapshot();
        } else {
            UpdateManager fallback;
            nextSnap = fallback.snapshot();
        }
        const bool updChanged = (impl_->updateSnap.phase != nextSnap.phase ||
                                 impl_->updateSnap.latestVersion != nextSnap.latestVersion ||
                                 impl_->updateSnap.updateAvailable != nextSnap.updateAvailable ||
                                 impl_->updateSnap.changelogs.size() != nextSnap.changelogs.size());
        impl_->updateSnap = std::move(nextSnap);

        if (cfgChanged) {
            impl_->invalidateAllTabs();
        } else if (updChanged) {
            impl_->invalidateTab(4);
        }
        impl_->hasShownOnce = true;

        if (initialTab >= 0 && initialTab <= 4) {
            impl_->activeTab = initialTab;
        }
        impl_->open = true;
        impl_->ensureWindow();
        impl_->rebindUpdateObserver();
        impl_->rebindDictDownloadObserver();
        if (impl_->cachedInstalledSysDicts.empty()) {
            impl_->cachedInstalledSysDicts = listActiveSystemDictionaries();
        }
        impl_->presentActiveTab(/*forceSidebarReload=*/true, /*resetScrollTop=*/cfgChanged);
        if (impl_->modelLibWindow && impl_->modelLibWindow.isVisible) {
            impl_->rebuildModelLibraryContent();
        }
        if (impl_->dictCatalogWindow && impl_->dictCatalogWindow.isVisible) {
            impl_->rebuildDictCatalogChromeAndList();
        }
        if (impl_->sysDictWindow && impl_->sysDictWindow.isVisible) {
            impl_->rebuildSysDictPickerContent();
        }
        macui::presentStandardWindow(impl_->window);

        // Refresh hardware/permissions, installed GGUF models, offline dictionaries, & OS voices off the UI thread.
        impl_->refreshSystemCapabilitiesAsync();
        impl_->refreshInstalledModelsAsync();
        impl_->refreshDictDiscoveryAsync();
        impl_->refreshOsVoicesAsync();
    }
}

void MacSettingsWindow::setTtsPreviewCallbacks(PreviewTtsCallback onPreview,
                                               CancelPreviewTtsCallback onCancel) {
    if (impl_) {
        impl_->onPreviewTts = std::move(onPreview);
        impl_->onCancelPreviewTts = std::move(onCancel);
    }
}

void MacSettingsWindow::close() {
    @autoreleasepool {
        if (impl_) {
            impl_->open = false;
            impl_->closeVoicePopover();
            impl_->stopVoicePreview();
            if (impl_->aboutProgressBar) [impl_->aboutProgressBar stopAnimation:nil];
            if (impl_->dictTabProgressBar) [impl_->dictTabProgressBar stopAnimation:nil];
            if (impl_->dictActiveRowBar) [impl_->dictActiveRowBar stopAnimation:nil];
            if (impl_->updateMgr) impl_->updateMgr->setObserver(nullptr);
            if (impl_->sysDictWindow) {
                [impl_->sysDictWindow makeFirstResponder:nil];
                [impl_->sysDictWindow orderOut:nil];
            }
            if (impl_->dictCatalogWindow) {
                [impl_->dictCatalogWindow makeFirstResponder:nil];
                [impl_->dictCatalogWindow orderOut:nil];
            }
            if (impl_->modelLibWindow) {
                [impl_->modelLibWindow makeFirstResponder:nil];
                [impl_->modelLibWindow orderOut:nil];
            }
            if (impl_->window) {
                [impl_->window makeFirstResponder:nil];
                [impl_->window orderOut:nil];
            }
        }
    }
}

void MacSettingsWindow::setClosedCallback(std::function<void()> cb) {
    if (impl_) impl_->onClosed = std::move(cb);
}

void MacSettingsWindow::syncRuntimeState(const AppConfig& liveCfg) {
    if (!impl_) return;
    syncRuntimeOverlayState(impl_->draft, liveCfg);
    syncRuntimeOverlayState(impl_->lastApplied, liveCfg);
}

bool MacSettingsWindow::isOpen() const {
    return impl_ && impl_->open;
}

bool MacSettingsWindow::isVisible() const {
    return impl_ && ((impl_->window && impl_->window.isVisible) ||
                     (impl_->modelLibWindow && impl_->modelLibWindow.isVisible) ||
                     (impl_->dictCatalogWindow && impl_->dictCatalogWindow.isVisible) ||
                     (impl_->sysDictWindow && impl_->sysDictWindow.isVisible));
}

bool MacSettingsWindow::isMinimized() const {
    return impl_ && ((impl_->window && impl_->window.isMiniaturized) ||
                     (impl_->modelLibWindow && impl_->modelLibWindow.isMiniaturized) ||
                     (impl_->dictCatalogWindow && impl_->dictCatalogWindow.isMiniaturized) ||
                     (impl_->sysDictWindow && impl_->sysDictWindow.isMiniaturized));
}

void MacSettingsWindow::bringToFront() {
    @autoreleasepool {
        if (!impl_) return;
        if (impl_->sysDictWindow && (impl_->sysDictWindow.isVisible || impl_->sysDictWindow.isMiniaturized)) {
            macui::presentStandardWindow(impl_->sysDictWindow);
        }
        if (impl_->dictCatalogWindow && (impl_->dictCatalogWindow.isVisible || impl_->dictCatalogWindow.isMiniaturized)) {
            macui::presentStandardWindow(impl_->dictCatalogWindow);
        }
        if (impl_->modelLibWindow && (impl_->modelLibWindow.isVisible || impl_->modelLibWindow.isMiniaturized)) {
            macui::presentStandardWindow(impl_->modelLibWindow);
        }
        if (impl_->window && (impl_->window.isVisible || impl_->window.isMiniaturized)) {
            macui::presentStandardWindow(impl_->window);
        }
    }
}

} // namespace hoverdict
