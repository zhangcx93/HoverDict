#pragma once

#include "common/types.h"

#include <string>
#include <vector>

namespace hoverdict {

enum class UiLang : uint8_t {
    En = 0,
    ZhHans,
    ZhHant,
    Tr,
    Ja,
    Ko,
    Es,
    Fr,
    De,
    Ru,
    Ar,
    Pt,
    It,
    Count
};

constexpr size_t kUiLangCount = static_cast<size_t>(UiLang::Count);

struct UiLangPreset {
    const char* code;           // "auto", "en", "zh-Hans", "tr", ...
    const wchar_t* nativeLabel; // Native display name for Settings picker
};

struct SourceLangPreset {
    const char* code;           // "en", "zh", "tr", "ja", "ko", "es", "fr", "de", "ru", "ar", "pt", "it"
    const char* englishName;    // "English", "Chinese", "Turkish", ...
    const wchar_t* nativeLabel; // "English", "中文", "Türkçe", ...
    const char* ocrPrefix;      // WinRT OCR BCP-47 prefix: "en", "zh", "tr", ...
};

struct TargetLangPreset {
    const char* value;          // Canonical config & LLM prompt name: "Simplified Chinese", "English", "Turkish", ...
    const wchar_t* label;       // Bilingual display label in dropdown
};

// Registries
const std::vector<UiLangPreset>& uiLanguagePresets();
const std::vector<SourceLangPreset>& sourceLanguagePresets();
const std::vector<TargetLangPreset>& targetLanguagePresets();

// System UI language detection & normalization
UiLang parseUiLanguageCode(const std::string& code);
std::string uiLanguageToCode(UiLang lang);
UiLang detectSystemUiLanguage();
UiLang resolveUiLanguage(const std::string& configPref);

// Smart fresh-install defaults derived from system UI language
std::string defaultTargetLanguageForUiLang(UiLang lang);
std::vector<std::string> defaultSourceLanguagesForUiLang(UiLang lang);
void applyFreshInstallLanguageDefaults(AppConfig& cfg);

// Helpers
bool isChineseTargetLanguage(const std::string& targetLanguage);
std::string normalizeSourceLanguageCode(const std::string& raw);
std::string sourceLanguageEnglishName(const std::string& code);
std::wstring sourceLanguageNativeLabel(const std::string& code);
std::string formatSourceLanguagesForPrompt(const std::vector<std::string>& codes);
std::wstring formatSourceLanguagesSummary(const std::vector<std::string>& codes);
const wchar_t* preferredCjkFontForUiLang(UiLang lang);
const wchar_t* preferredLocaleForUiLang(UiLang lang);

enum class StrId : uint16_t {
    // Common buttons & status
    Ok = 0,
    Cancel,
    SaveAndApply,
    Apply,
    Close,
    Back,
    Next,
    Skip,
    SkipForNow,
    Done,
    Finish,
    Download,
    Downloading,
    Installed,
    Delete,
    Remove,
    Browse,
    Select,
    Copy,
    Copied,
    Retry,
    Lookup,
    Translate,
    Settings,
    SetupGuide,
    Auto,
    Dark,
    Light,
    On,
    Off,
    Active,
    Unsaved,
    InEffect,
    Busy,
    Available,

    // Tray icon
    TrayOpenMain,
    TrayEnabledFmt,       // "Enabled (Hold {0} {1}ms)"
    TrayAutoRead,
    TrayPreviewPopup,
    TrayImportDict,
    TraySetupGuide,
    TraySettings,
    TrayOpenConfig,
    TrayQuit,
    TrayPausedTag,

    // PopupWindow
    PopupNotFoundFetching, // "Not in offline dictionary, fetching AI context…"
    PopupNotFound,         // "Not found in offline dictionary"
    PopupAiHeader,         // "Context & Translation"
    PopupAiContextHeader,  // "In Context" (when word is not inside a sentence)
    PopupFallbackLoading,  // "Identifying word with AI…"
    PopupFallbackFailed,   // "Could not identify word at cursor"
    PopupFallbackTitle,    // "Recognizing…"

    // MainWindow
    MainSearchCue,
    MainHoverPaused,
    MainHoverActiveFmt,    // "Hover: {0} · {1}ms"
    MainTipHoverActive,
    MainTipHoverPaused,
    MainStatusDictFmt,     // "Offline Dictionary: {0} entries   ·   AI: {1}"
    MainStatusHoldFmt,     // "Hold {0} ({1} ms) over any word on screen, or type above to search."
    MainPreviewPopup,
    MainSandboxHeaderFmt,  // "TRY HOVER LOOKUP RIGHT HERE  ·  HOLD {0}"
    MainQuickExamples,
    MainRecent,
    MainWordAiBadge,
    MainWordMissingLoading,
    MainWordMissingHint,
    MainAiCardLoadingTitle,
    MainAiAnalyzingFmt,    // "Analyzing with {0}..."
    MainAiWordHeader,
    MainAiSentenceHeader,
    MainAiUnavailable,
    MainSentencePressEnter,
    MainNotePrefix,
    MainSetupBannerTitle,
    MainSetupBannerBody,
    MainOpenSetupBtn,

    // Settings Window Chrome & Tabs
    SetWindowTitle,
    SetTabAiSetup,
    SetTabModelLibrary,
    SetTabGeneral,
    SetTabDictionaries,
    SetLocalStorage,
    SetModelSingular,
    SetModelPlural,
    SetHdrAiTitle,
    SetHdrAiSub,
    SetHdrLibTitle,
    SetHdrLibSub,
    SetHdrGenTitle,
    SetHdrGenSub,
    SetHdrDictTitle,
    SetHdrDictSub,
    SetBtnAdvanced,
    SetBtnAddLocal,
    SetBtnOpenFolder,
    SetBtnAddDict,
    SetPendingFmt,         // "Pending: {0}"

    // Settings - AI Setup
    SetSecAiProvider,
    SetProvBuiltinTitle,
    SetProvBuiltinSub,
    SetProvExternalTitle,
    SetProvExternalSub,
    SetProvCloudTitle,
    SetProvCloudSub,
    SetProvOffTitle,
    SetProvOffSub,
    SetSecBuiltinCfg,
    SetLblVisionModel,
    SetLblTranslateModel,
    SetNoVisionInstalled,
    SetDownloadFromLibHint,
    SetSameAsVision,
    SetSingleModelSub,
    SetLblHwAccel,
    SetAccelCpuOnly,
    SetBtnTestConn,
    SetBtnDownloadModels,
    SetSecExternalCfg,
    SetBtnAutoDetect,
    SetLblPrimaryEp,
    SetLblPrimaryModel,
    SetLblSplitTransEp,
    SetLblSplitTransModel,
    SetLblLocalApiKey,
    SetExtStopNote,
    SetSecCloudCfg,
    SetLblCloudEp,
    SetLblModelName,
    SetLblApiKey,
    SetCloudStopNote,
    SetSecOfflineMode,
    SetOfflineModeDesc,

    // Settings - Model Library
    SetSecLocalModelStorage,
    SetSubTabInstalledFmt, // "Installed ({0})"
    SetSubTabOfficial,
    SetSubTabHuggingFace,
    SetSecInstalledModels,
    SetSelectActiveHint,
    SetNoModelsInstalled,
    SetSecOfficialCatalog,
    SetOfficialCatalogSub,
    SetFilterAll,
    SetFilterVision,
    SetFilterTranslators,
    SetSecHfMarket,
    SetHfMarketSub,
    SetBtnLookup,
    SetBtnLookingUp,
    SetBtnDownloadSelectedFmt, // "Download Selected ({0})"
    SetToggleDedicatedMt,

    // Settings - General
    SetSecHoverTrigger,
    SetLblHoldShortcut,
    SetLblHoldDelay,
    SetTogglePrefetchTitle,
    SetTogglePrefetchSub,
    SetSecStartup,
    SetToggleLaunchStartupTitle,
    SetToggleLaunchStartupSub,
    SetToggleStartMinimizedTitle,
    SetToggleStartMinimizedSub,
    SetSecAppearanceLang,
    SetLblTheme,
    SetLblUiLanguage,
    SetLblSourceLanguages,
    SetSourceLangHint,
    SetLblTargetLanguage,
    SetToggleAutoDismiss,
    SetSecPronunciation,
    SetToggleAutoRead,
    SetLblVoiceAccent,
    SetAccentUs,
    SetAccentUk,
    SetBtnRunSetupGuide,

    // Settings - Dictionaries
    SetSecDictPriority,
    SetNoDictsConfigured,
    SetBtnMoveUp,
    SetBtnMoveDown,
    SetSecDictDownload,
    SetDictDownloadSub,
    SetDictInstalledBadge,

    // Advanced & Model Dialogs
    DlgAdvTitle,
    DlgAdvSecRuntime,
    DlgAdvLblGpuLayers,
    DlgAdvLblCtxSize,
    DlgAdvLblVisionPort,
    DlgAdvLblTransPort,
    DlgAdvLblDevice,
    DlgAdvLblFlashAttn,
    DlgAdvLblCpuThreads,
    DlgAdvLblServerExe,
    DlgAdvSecVisionNet,
    DlgAdvToggleVision,
    DlgAdvLblTimeout,
    DlgAdvSecHfDownloads,
    DlgAdvLblHfMirror,
    DlgAdvLblHfToken,
    DlgAdvBtnTestActive,
    DlgManualTitle,
    DlgManualLblName,
    DlgManualLblModelFile,
    DlgManualLblMmproj,
    DlgManualRoleVlm,
    DlgManualRoleTrans,
    DlgManualBtnAdd,
    DlgDelTitle,
    DlgDelMsgFmt,          // "Remove \"{0}\"? Deleting its GGUF files from disk will free {1}."
    DlgDelBtnFiles,
    DlgDelBtnUnlink,

    // Onboarding / First-Run Tutorial
    OnbWindowTitle,
    OnbWelcomeTitle,
    OnbStep1Name,
    OnbStep2Name,
    OnbStep3Name,
    OnbStep4Name,
    OnbStep1Title,
    OnbStep1Sub,
    OnbStep1SourceLbl,
    OnbStep1SourceHint,
    OnbStep1TargetLbl,
    OnbStep1TargetHint,
    OnbStep2Title,
    OnbStep2Sub,
    OnbStep2InstalledTitle,
    OnbStep2RecommendedTitle,
    OnbStep2ImportBtn,
    OnbStep2NoDictTip,
    OnbStep3Title,
    OnbStep3Sub,
    OnbStep3InstalledTitle,
    OnbStep3RecommendedTitle,
    OnbStep3AltTitle,
    OnbStep3UseCloudOrOllama,
    OnbStep3UseOfflineOnly,
    OnbStep4Title,
    OnbStep4Sub,
    OnbTip1Title,
    OnbTip1BodyFmt,        // "Hold {0} ({1} ms) over any word in browsers, PDFs, code editors, or games."
    OnbTip2Title,
    OnbTip2Body,
    OnbTip3Title,
    OnbTip3Body,
    OnbBtnStart,
    OnbStep2BrowseAllBtn,

    // Footer, Pipeline, Dropdowns & Statuses
    SetFooterDefaultTip,
    SetFooterSaved,
    SetFooterDownloadingFmt,     // "Downloading {0}  {1}%"
    SetFooterRemovingFmt,        // "Removing {0}..."
    SetFooterDownloadedModelFmt, // "Downloaded {0} — select it in AI Setup"
    SetFooterDownloadCancelled,
    SetFooterDownloadFailedFmt,  // "Download failed: {0}"
    SetFooterDeletedFreedFmt,    // "Deleted {0} (freed {1})"
    SetFooterRemovedFromLibFmt,  // "Removed {0} from library"
    SetFooterDeleteFailedFmt,    // "Delete failed: {0}"
    SetFooterAddedManual,
    SetPipeOffline,
    SetPipeNotConfigured,
    SetPipeNoModelSet,
    SetPipeNoModelInstalled,
    SetPipeNoVisionInstalled,
    SetPipeSplitTag,
    SetPipeBuiltinName,

    // AI Setup Dropdowns, Hardware & Statuses
    SetDropVisionTranslateTag,
    SetDropNoVlmTitle,
    SetDropNoVlmSub,
    SetDropSameAsVisionSub,
    SetDropDedicatedMtSplit,
    SetDropTextLlmSplit,
    SetDropVlmSplit,
    SetTagLocalVlm,
    SetTagSplitTranslator,
    SetHwProbing,
    SetHwGpuNone,
    SetHwNpuNone,
    SetHwNeedsNpuRuntime,
    SetHwModeCpuNote,
    SetHwModeNpuMissing,
    SetHwModeNpuNote,
    SetHwModeGpuOk,
    SetHwModeGpuMissing,
    SetHwModeAutoNote,
    SetStatusScanningExt,
    SetStatusDetectedFmt,        // "Detected {0}"
    SetStatusNoExtFound,
    SetStatusTestingBuiltin,
    SetStatusTestingExt,
    SetStatusTestingCloud,
    SetStatusTestingFmt,         // "Testing {0}..."

    // Model Library, Official Catalog & HF Market
    SetLibAcrossModelsFmt,       // "across {0} installed model(s)"
    SetLibFreeDiskFmt,           // "{0} free"
    SetLibRoleVlm,
    SetLibRoleTranslator,
    SetLibInUseActive,
    SetLibInUseVision,
    SetLibInUseTranslator,
    SetLibInUseMt,
    SetLibVisionTag,
    SetLibDiskUnit,
    SetLibQualShort,
    SetLibSpdShort,
    SetLibOnDiskFmt,             // "On disk · {0}"
    SetLibIncludeVisionFmt,      // "Include Vision projector ({0} · {1})"
    SetMarketEnterRepoHint,
    SetMarketSearching,
    SetMarketFoundReposFmt,      // "Found {0} GGUF repositories — pick one to inspect"
    SetMarketFetchingFilesFmt,   // "Fetching GGUF files for {0}..."
    SetMarketFoundQuantsFmt,     // "Found {0} GGUF quantization(s)"
    ModelBadgeRecommended,
    ModelBadgeBestTranslator,
    ModelBadgeFastVision,
    ModelBadgeUltraLightMt,
    ModelBadgeBalancedLight,
    ModelBadgeDeepContext,
    ModelBadgeHighQuality,
    ModelBadgeUltraLight,
    ModelBadgeFlagshipMoe,
    ModelBadgeFlagshipMt,
    ModelDescQwen35_9B,
    ModelDescHyMt3_7B,
    ModelDescQwen3Vl_4B,
    ModelDescHyMt3_1_8B,
    ModelDescQwen35_4B,
    ModelDescQwen3_14B,
    ModelDescGemma4_12B,
    ModelDescQwen35_2B,
    ModelDescGemma4_26B,
    ModelDescHyMt3_30B,

    // Input Cue Banners & File Picker Titles
    CueAdvDevice,
    CueAdvCpuThreads,
    CueAdvHfToken,
    CueExtTransEp,
    CueExtTransModel,
    CueOptional,
    CueMarketQuery,
    CueManualName,
    CueManualModelPath,
    CueManualMmprojPath,
    BrowseTitleLlamaExe,
    BrowseTitleDict,
    BrowseTitleGguf,
    BrowseTitleMmproj,

    // Dictionary Selector Popup
    DlgDictTitle,
    DlgDictSub,
    DlgDictSourceLang,
    DlgDictTargetLang,
    DlgDictAllLanguages,
    DlgDictSearchCue,
    DlgDictSwapTip,
    DlgDictCatalogCountFmt,      // "{0} dictionaries"
    DlgDictLoadingMore,
    DlgDictEmptyTitle,
    DlgDictEmptyHint,
    DlgDictShowAllBtn,
    DlgDictImportLocalBtn,
    SetBtnBrowseDicts,
    SetDictBrowseCardSub,
    DictStageDownloading,
    DictStageExtracting,
    DictStageIndexing,

    Count
};

const char* trUtf8(UiLang lang, StrId id);
std::wstring trW(UiLang lang, StrId id);
std::wstring trFmtW(UiLang lang, StrId id,
                    const std::wstring& a0,
                    const std::wstring& a1 = L"",
                    const std::wstring& a2 = L"");

// Localized catalog metadata helpers
std::wstring localizedModelTierBadge(UiLang lang, const std::string& modelId, const std::string& fallback);
std::wstring localizedModelSummary(UiLang lang, const std::string& modelId, const std::string& fallback);
std::wstring localizedDictWordsLabel(UiLang lang, uint32_t headwords, const std::string& fallback);
std::wstring localizedDictSummary(UiLang lang, const std::string& dictId, uint32_t headwords, const std::string& fallback);
std::wstring localizedDictLanguageName(UiLang lang, const std::string& isoCode);
std::wstring localizedUiLangAutoLabel(UiLang lang);

} // namespace hoverdict
