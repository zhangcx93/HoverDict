#include "common/i18n.h"
#include "common/utf8.h"

#include <windows.h>
#include <algorithm>
#include <array>

namespace hoverdict {

namespace {

constexpr size_t kStrCount = static_cast<size_t>(StrId::Count);

struct LangTable {
    std::array<const char*, kStrCount> entries{};
};

void setStr(LangTable& t, StrId id, const char* s) {
    t.entries[static_cast<size_t>(id)] = s;
}

LangTable buildEn() {
    LangTable t{};
    setStr(t, StrId::Ok, "OK");
    setStr(t, StrId::Cancel, "Cancel");
    setStr(t, StrId::SaveAndApply, "Save & Apply");
    setStr(t, StrId::Apply, "Apply");
    setStr(t, StrId::Close, "Close");
    setStr(t, StrId::Back, "Back");
    setStr(t, StrId::Next, "Next");
    setStr(t, StrId::Skip, "Skip");
    setStr(t, StrId::SkipForNow, "Skip for now");
    setStr(t, StrId::Done, "Done");
    setStr(t, StrId::Finish, "Finish");
    setStr(t, StrId::Download, "Download");
    setStr(t, StrId::Downloading, "Downloading...");
    setStr(t, StrId::Installed, "Installed");
    setStr(t, StrId::Delete, "Delete");
    setStr(t, StrId::Remove, "Remove");
    setStr(t, StrId::Browse, "Browse...");
    setStr(t, StrId::Select, "Select");
    setStr(t, StrId::Copy, "Copy");
    setStr(t, StrId::Copied, "Copied");
    setStr(t, StrId::Retry, "Retry");
    setStr(t, StrId::Lookup, "Lookup");
    setStr(t, StrId::Translate, "Translate");
    setStr(t, StrId::Settings, "Settings");
    setStr(t, StrId::SetupGuide, "Setup Guide");
    setStr(t, StrId::Auto, "Auto");
    setStr(t, StrId::Dark, "Dark");
    setStr(t, StrId::Light, "Light");
    setStr(t, StrId::On, "On");
    setStr(t, StrId::Off, "Off");
    setStr(t, StrId::Active, "ACTIVE");
    setStr(t, StrId::Unsaved, "UNSAVED");
    setStr(t, StrId::InEffect, "IN EFFECT");
    setStr(t, StrId::Busy, "Busy...");
    setStr(t, StrId::Available, "Available");

    setStr(t, StrId::TrayOpenMain, "Open HoverDict");
    setStr(t, StrId::TrayEnabledFmt, "Enabled (Hold {0} {1}ms)");
    setStr(t, StrId::TrayAutoRead, "Auto-Read on Hover");
    setStr(t, StrId::TrayPreviewPopup, "Preview Popup Card...");
    setStr(t, StrId::TrayImportDict, "Import Dictionary (.hdict / .ifo / .mdx)...");
    setStr(t, StrId::TraySetupGuide, "Setup Guide...");
    setStr(t, StrId::TraySettings, "Settings...");
    setStr(t, StrId::TrayOpenConfig, "Open config.json");
    setStr(t, StrId::TrayQuit, "Exit HoverDict");
    setStr(t, StrId::TrayPausedTag, "[Paused]");

    setStr(t, StrId::PopupNotFoundFetching, "Not in offline dictionary, fetching AI context...");
    setStr(t, StrId::PopupNotFound, "Not found in offline dictionary");
    setStr(t, StrId::PopupAiHeader, "Context & Translation");
    setStr(t, StrId::PopupAiContextHeader, "In Context");
    setStr(t, StrId::PopupFallbackLoading, "Identifying word & context with AI...");
    setStr(t, StrId::PopupFallbackFailed, "Could not identify word (AI unavailable)");
    setStr(t, StrId::PopupFallbackTitle, "Recognizing...");

    setStr(t, StrId::MainSearchCue, "Type a word or sentence to look up / translate...");
    setStr(t, StrId::MainHoverPaused, "Hover: Paused");
    setStr(t, StrId::MainHoverActiveFmt, "Hover: {0} \xC2\xB7 {1}ms");
    setStr(t, StrId::MainTipHoverActive, "Hover lookup active (click to pause)");
    setStr(t, StrId::MainTipHoverPaused, "Hover lookup paused (click to resume)");
    setStr(t, StrId::MainStatusDictFmt, "Offline Dictionary: {0} entries   \xC2\xB7   AI: {1}");
    setStr(t, StrId::MainStatusHoldFmt, "Hold {0} ({1} ms) over any word on screen, or type above to search.");
    setStr(t, StrId::MainPreviewPopup, "Preview Popup");
    setStr(t, StrId::MainSandboxHeaderFmt, "TRY HOVER LOOKUP RIGHT HERE  \xC2\xB7  HOLD {0}");
    setStr(t, StrId::MainQuickExamples, "QUICK LOOKUP EXAMPLES");
    setStr(t, StrId::MainRecent, "RECENT");
    setStr(t, StrId::MainWordAiBadge, "AI Explain");
    setStr(t, StrId::MainWordMissingLoading, "Not in offline dictionary, fetching AI explanation...");
    setStr(t, StrId::MainWordMissingHint, "Not in offline dictionary \xE2\x80\x94 press Enter or click Lookup for AI explanation.");
    setStr(t, StrId::MainAiCardLoadingTitle, "AI Context & Translation");
    setStr(t, StrId::MainAiAnalyzingFmt, "Analyzing with {0}...");
    setStr(t, StrId::MainAiWordHeader, "Context & Example");
    setStr(t, StrId::MainAiSentenceHeader, "Sentence Translation");
    setStr(t, StrId::MainAiUnavailable, "AI Translation Unavailable");
    setStr(t, StrId::MainSentencePressEnter, "Press Enter or click Translate to translate this sentence.");
    setStr(t, StrId::MainNotePrefix, "Note \xC2\xB7 ");
    setStr(t, StrId::MainSetupBannerTitle, "Finish setting up offline dictionary & AI model");
    setStr(t, StrId::MainSetupBannerBody, "Download an offline dictionary for instant lookup and a local AI model for contextual translation.");
    setStr(t, StrId::MainOpenSetupBtn, "Setup Guide");

    setStr(t, StrId::SetWindowTitle, "HoverDict Settings");
    setStr(t, StrId::SetTabAiSetup, "AI Setup");
    setStr(t, StrId::SetTabModelLibrary, "Model Library");
    setStr(t, StrId::SetTabGeneral, "General");
    setStr(t, StrId::SetTabDictionaries, "Dictionaries");
    setStr(t, StrId::SetLocalStorage, "LOCAL STORAGE");
    setStr(t, StrId::SetModelSingular, "model");
    setStr(t, StrId::SetModelPlural, "models");
    setStr(t, StrId::SetHdrAiTitle, "AI Setup & Active Provider");
    setStr(t, StrId::SetHdrAiSub, "Choose one exclusive AI source, active local model, and hardware acceleration");
    setStr(t, StrId::SetHdrLibTitle, "Model Library & Downloads");
    setStr(t, StrId::SetHdrLibSub, "Download GGUF models, inspect disk space, and remove unused files");
    setStr(t, StrId::SetHdrGenTitle, "General & Languages");
    setStr(t, StrId::SetHdrGenSub, "Hover shortcut, startup, UI language, lookup languages, translation & pronunciation");
    setStr(t, StrId::SetHdrDictTitle, "Offline Dictionaries");
    setStr(t, StrId::SetHdrDictSub, "Instant <1ms local lookup (.hdict, StarDict .ifo, MDict .mdx)");
    setStr(t, StrId::SetBtnAdvanced, "Advanced Settings...");
    setStr(t, StrId::SetBtnAddLocal, "+ Add Local...");
    setStr(t, StrId::SetBtnOpenFolder, "Open Folder");
    setStr(t, StrId::SetBtnAddDict, "+ Add Dictionary");
    setStr(t, StrId::SetPendingFmt, "Pending: {0}");

    setStr(t, StrId::SetSecAiProvider, "AI PROVIDER (EXCLUSIVELY ONE ACTIVE AT A TIME)");
    setStr(t, StrId::SetProvBuiltinTitle, "Built-in Local (llama.cpp)");
    setStr(t, StrId::SetProvBuiltinSub, "Official HoverDict engine \xC2\xB7 runs Model Library GGUFs");
    setStr(t, StrId::SetProvExternalTitle, "External Local (Ollama / LM Studio)");
    setStr(t, StrId::SetProvExternalSub, "Use your own local Ollama (11434) or LM Studio server");
    setStr(t, StrId::SetProvCloudTitle, "Custom / Cloud API");
    setStr(t, StrId::SetProvCloudSub, "OpenAI, Gemini, DeepSeek, or custom API link");
    setStr(t, StrId::SetProvOffTitle, "Offline Only");
    setStr(t, StrId::SetProvOffSub, "Instant offline dictionaries only \xC2\xB7 0 AI overhead");
    setStr(t, StrId::SetSecBuiltinCfg, "BUILT-IN LOCAL (LLAMA.CPP) CONFIGURATION");
    setStr(t, StrId::SetLblVisionModel, "Word & Sentence Detection (Vision)");
    setStr(t, StrId::SetLblTranslateModel, "Translation Model");
    setStr(t, StrId::SetNoVisionInstalled, "No Vision model installed");
    setStr(t, StrId::SetDownloadFromLibHint, "Download a Vision model from Model Library");
    setStr(t, StrId::SetSameAsVision, "Same as Vision Model (All-in-One)");
    setStr(t, StrId::SetSingleModelSub, "Single model does detection & translation");
    setStr(t, StrId::SetLblHwAccel, "Hardware Acceleration");
    setStr(t, StrId::SetAccelCpuOnly, "CPU Only");
    setStr(t, StrId::SetBtnTestConn, "Test Connection");
    setStr(t, StrId::SetBtnDownloadModels, "Download Models \xE2\x86\x92");
    setStr(t, StrId::SetSecExternalCfg, "EXTERNAL LOCAL SERVER (OLLAMA / LM STUDIO / CUSTOM LOCAL)");
    setStr(t, StrId::SetBtnAutoDetect, "Auto-Detect Running");
    setStr(t, StrId::SetLblPrimaryEp, "Primary Endpoint URL (OpenAI-compatible /v1/chat/completions)");
    setStr(t, StrId::SetLblPrimaryModel, "Primary Model Name");
    setStr(t, StrId::SetLblSplitTransEp, "Split Translator Endpoint URL (Optional)");
    setStr(t, StrId::SetLblSplitTransModel, "Split Translator Model (Optional)");
    setStr(t, StrId::SetLblLocalApiKey, "Local API Key (Optional)");
    setStr(t, StrId::SetExtStopNote, "Built-in llama-server stops automatically when External Local is active");
    setStr(t, StrId::SetSecCloudCfg, "CUSTOM / CLOUD API CONFIGURATION (OPENAI-COMPATIBLE)");
    setStr(t, StrId::SetLblCloudEp, "Custom / Cloud API Endpoint URL");
    setStr(t, StrId::SetLblModelName, "Model Name");
    setStr(t, StrId::SetLblApiKey, "API Key");
    setStr(t, StrId::SetCloudStopNote, "Built-in llama-server stops automatically when Custom / Cloud API is active");
    setStr(t, StrId::SetSecOfflineMode, "OFFLINE DICTIONARY MODE");
    setStr(t, StrId::SetOfflineModeDesc, "AI context extraction and sentence translation are disabled. HoverDict uses offline dictionaries only with zero GPU, NPU, or network usage.");

    setStr(t, StrId::SetSecLocalModelStorage, "LOCAL MODEL STORAGE");
    setStr(t, StrId::SetSubTabInstalledFmt, "Installed ({0})");
    setStr(t, StrId::SetSubTabOfficial, "Official Catalog");
    setStr(t, StrId::SetSubTabHuggingFace, "Hugging Face");
    setStr(t, StrId::SetSecInstalledModels, "INSTALLED GGUF MODELS");
    setStr(t, StrId::SetSelectActiveHint, "Select active models in AI Setup");
    setStr(t, StrId::SetNoModelsInstalled, "No local GGUF models installed yet. Switch to Official Catalog or Hugging Face above to download.");
    setStr(t, StrId::SetSecOfficialCatalog, "OFFICIAL RECOMMENDED MODELS");
    setStr(t, StrId::SetOfficialCatalogSub, "Curated GGUF models for Built-in llama.cpp (select active model in AI Setup)");
    setStr(t, StrId::SetFilterAll, "All Models");
    setStr(t, StrId::SetFilterVision, "Vision (VLM)");
    setStr(t, StrId::SetFilterTranslators, "Translators");
    setStr(t, StrId::SetSecHfMarket, "DOWNLOAD FROM HUGGING FACE MARKET");
    setStr(t, StrId::SetHfMarketSub, "Type any repo ID (owner/repo or owner/repo:Q4_K_M), paste a Hugging Face URL, or search by keyword");
    setStr(t, StrId::SetBtnLookup, "Lookup");
    setStr(t, StrId::SetBtnLookingUp, "Looking up...");
    setStr(t, StrId::SetBtnDownloadSelectedFmt, "Download Selected ({0})");
    setStr(t, StrId::SetToggleDedicatedMt, "Use Dedicated Translator prompt mode (recommended for Hy-MT / TranslateGemma)");

    setStr(t, StrId::SetSecHoverTrigger, "HOVER TRIGGER");
    setStr(t, StrId::SetLblHoldShortcut, "Hold Shortcut");
    setStr(t, StrId::SetLblHoldDelay, "Hold Delay");
    setStr(t, StrId::SetTogglePrefetchTitle, "Pre-lookup on key press");
    setStr(t, StrId::SetTogglePrefetchSub, "Capture silently while holding multi-key combo for 0ms popup latency");
    setStr(t, StrId::SetSecStartup, "STARTUP");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "Launch at Windows startup");
    setStr(t, StrId::SetToggleLaunchStartupSub, "Start HoverDict automatically when you sign in to Windows");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "Start minimized to system tray");
    setStr(t, StrId::SetToggleStartMinimizedSub, "Hide main window on launch and run quietly in the system tray");
    setStr(t, StrId::SetSecAppearanceLang, "APPEARANCE & LANGUAGES");
    setStr(t, StrId::SetLblTheme, "Appearance Theme");
    setStr(t, StrId::SetLblUiLanguage, "Interface Language");
    setStr(t, StrId::SetLblSourceLanguages, "Prioritized Lookup Languages");
    setStr(t, StrId::SetSourceLangHint, "Hint for fast word pickup; unselected languages still work automatically via AI fallback.");
    setStr(t, StrId::SetLblTargetLanguage, "Translate To");
    setStr(t, StrId::SetToggleAutoDismiss, "Auto-hide popup when cursor leaves");
    setStr(t, StrId::SetSecPronunciation, "PRONUNCIATION (TTS)");
    setStr(t, StrId::SetToggleAutoRead, "Auto-read word pronunciation on hover");
    setStr(t, StrId::SetLblVoiceAccent, "English Voice Accent");
    setStr(t, StrId::SetAccentUs, "US English");
    setStr(t, StrId::SetAccentUk, "UK English");
    setStr(t, StrId::SetBtnRunSetupGuide, "Run Setup Guide...");

    setStr(t, StrId::SetSecDictPriority, "PRIORITY ORDER (TOP TO BOTTOM)");
    setStr(t, StrId::SetNoDictsConfigured, "No dictionaries configured");
    setStr(t, StrId::SetBtnMoveUp, "Move Up");
    setStr(t, StrId::SetBtnMoveDown, "Move Down");
    setStr(t, StrId::SetSecDictDownload, "DOWNLOAD OFFLINE DICTIONARIES");
    setStr(t, StrId::SetDictDownloadSub, "Open-source dictionaries installed directly into HoverDict's dicts/ folder");
    setStr(t, StrId::SetDictInstalledBadge, "Installed \xE2\x9C\x93");

    setStr(t, StrId::DlgAdvTitle, "Advanced AI & Runtime Settings");
    setStr(t, StrId::DlgAdvSecRuntime, "BUILT-IN LLAMA.CPP ACCELERATION & RUNTIME");
    setStr(t, StrId::DlgAdvLblGpuLayers, "GPU Layers (-ngl)");
    setStr(t, StrId::DlgAdvLblCtxSize, "Context Size (-c)");
    setStr(t, StrId::DlgAdvLblVisionPort, "Vision Port");
    setStr(t, StrId::DlgAdvLblTransPort, "Translator Port");
    setStr(t, StrId::DlgAdvLblDevice, "Device Override (--device)");
    setStr(t, StrId::DlgAdvLblFlashAttn, "Flash Attention");
    setStr(t, StrId::DlgAdvLblCpuThreads, "CPU Threads");
    setStr(t, StrId::DlgAdvLblServerExe, "Built-in Runtime Executable (llama-server.exe)");
    setStr(t, StrId::DlgAdvSecVisionNet, "VISION & NETWORK");
    setStr(t, StrId::DlgAdvToggleVision, "Send ROI Vision screenshot to verify OCR, math, code & fallback languages");
    setStr(t, StrId::DlgAdvLblTimeout, "Timeout");
    setStr(t, StrId::DlgAdvSecHfDownloads, "HUGGING FACE MODEL DOWNLOADS");
    setStr(t, StrId::DlgAdvLblHfMirror, "Download Mirror URL");
    setStr(t, StrId::DlgAdvLblHfToken, "HF Access Token (Optional)");
    setStr(t, StrId::DlgAdvBtnTestActive, "Test Active Server");
    setStr(t, StrId::DlgManualTitle, "Add Local GGUF Model");
    setStr(t, StrId::DlgManualLblName, "Display Name (optional)");
    setStr(t, StrId::DlgManualLblModelFile, "Model GGUF File *");
    setStr(t, StrId::DlgManualLblMmproj, "Vision Projector (mmproj.gguf, optional for VLM)");
    setStr(t, StrId::DlgManualRoleVlm, "Vision + Translate (VLM)");
    setStr(t, StrId::DlgManualRoleTrans, "Translator Only");
    setStr(t, StrId::DlgManualBtnAdd, "Add Model");
    setStr(t, StrId::DlgDelTitle, "Delete Model");
    setStr(t, StrId::DlgDelMsgFmt, "Remove \"{0}\"? Deleting its GGUF files from disk will free {1}.");
    setStr(t, StrId::DlgDelBtnFiles, "Delete Files");
    setStr(t, StrId::DlgDelBtnUnlink, "Unlink Only");

    setStr(t, StrId::OnbWindowTitle, "HoverDict Quick Setup");
    setStr(t, StrId::OnbWelcomeTitle, "Welcome to HoverDict");
    setStr(t, StrId::OnbStep1Name, "1. Languages");
    setStr(t, StrId::OnbStep2Name, "2. Dictionary");
    setStr(t, StrId::OnbStep3Name, "3. AI Model");
    setStr(t, StrId::OnbStep4Name, "4. Ready");
    setStr(t, StrId::OnbStep1Title, "Choose Your Languages");
    setStr(t, StrId::OnbStep1Sub, "Select the languages you read most often and the language you want translations in.");
    setStr(t, StrId::OnbStep1SourceLbl, "Languages You Read (Multi-Select)");
    setStr(t, StrId::OnbStep1SourceHint, "Prioritizes fast word pickup. Any other language (e.g. Arabic) still works via AI fallback.");
    setStr(t, StrId::OnbStep1TargetLbl, "Translate To");
    setStr(t, StrId::OnbStep1TargetHint, "Explanations and full-sentence translations will appear in this language.");
    setStr(t, StrId::OnbStep2Title, "Download an Offline Dictionary");
    setStr(t, StrId::OnbStep2Sub, "Offline dictionaries give instant <1ms word cards before AI finishes analyzing context.");
    setStr(t, StrId::OnbStep2InstalledTitle, "Installed Dictionaries");
    setStr(t, StrId::OnbStep2RecommendedTitle, "Recommended Downloads");
    setStr(t, StrId::OnbStep2ImportBtn, "Import Local Dictionary...");
    setStr(t, StrId::OnbStep2NoDictTip, "You can skip this step and rely on AI alone, or download dictionaries later in Settings.");
    setStr(t, StrId::OnbStep3Title, "Set Up AI Model");
    setStr(t, StrId::OnbStep3Sub, "AI enables contextual translation, mixed languages, math/code adaptation, and universal language fallback.");
    setStr(t, StrId::OnbStep3InstalledTitle, "Ready Local Models");
    setStr(t, StrId::OnbStep3RecommendedTitle, "Recommended Local Vision Models");
    setStr(t, StrId::OnbStep3AltTitle, "Other Options");
    setStr(t, StrId::OnbStep3UseCloudOrOllama, "Use Ollama / Cloud API (configure in Settings)");
    setStr(t, StrId::OnbStep3UseOfflineOnly, "Offline dictionaries only (skip AI)");
    setStr(t, StrId::OnbStep4Title, "You're Ready to Hover!");
    setStr(t, StrId::OnbStep4Sub, "Here's a 10-second overview of how HoverDict works everywhere on Windows.");
    setStr(t, StrId::OnbTip1Title, "Hold Shortcut Over Any Word");
    setStr(t, StrId::OnbTip1BodyFmt, "Hold {0} ({1} ms) over any word in browsers, PDFs, code editors, or games.");
    setStr(t, StrId::OnbTip2Title, "Smart Multi-Language + Automatic Fallback");
    setStr(t, StrId::OnbTip2Body, "Your prioritized languages pick up instantly; any other script automatically falls back to AI Vision.");
    setStr(t, StrId::OnbTip3Title, "Customize Anytime");
    setStr(t, StrId::OnbTip3Body, "Click the HoverDict tray icon anytime to search, manage dictionaries/models, or change UI language in Settings.");
    setStr(t, StrId::OnbBtnStart, "Start Using HoverDict");
    setStr(t, StrId::OnbStep2BrowseAllBtn, "Browse All Dictionaries (Source \xE2\x86\x92 Target)...");

    setStr(t, StrId::SetFooterDefaultTip, "Changes apply after clicking Save & Apply");
    setStr(t, StrId::SetFooterSaved, "Settings saved and applied");
    setStr(t, StrId::SetFooterDownloadingFmt, "Downloading {0}  {1}%");
    setStr(t, StrId::SetFooterRemovingFmt, "Removing {0}...");
    setStr(t, StrId::SetFooterDownloadedModelFmt, "Downloaded {0} — select it in AI Setup");
    setStr(t, StrId::SetFooterDownloadCancelled, "Download cancelled");
    setStr(t, StrId::SetFooterDownloadFailedFmt, "Download failed: {0}");
    setStr(t, StrId::SetFooterDeletedFreedFmt, "Deleted {0} (freed {1})");
    setStr(t, StrId::SetFooterRemovedFromLibFmt, "Removed {0} from library");
    setStr(t, StrId::SetFooterDeleteFailedFmt, "Delete failed: {0}");
    setStr(t, StrId::SetFooterAddedManual, "Added model to library — select it in AI Setup when ready");
    setStr(t, StrId::SetPipeOffline, "Offline Only (0 VRAM / 0 network)");
    setStr(t, StrId::SetPipeNotConfigured, "Not configured");
    setStr(t, StrId::SetPipeNoModelSet, "No model set");
    setStr(t, StrId::SetPipeNoModelInstalled, "No model installed");
    setStr(t, StrId::SetPipeNoVisionInstalled, "No Vision model installed");
    setStr(t, StrId::SetPipeSplitTag, "Split");
    setStr(t, StrId::SetPipeBuiltinName, "Built-in llama.cpp");

    setStr(t, StrId::SetDropVisionTranslateTag, "Vision + Translate");
    setStr(t, StrId::SetDropNoVlmTitle, "No Vision (VLM) model installed yet");
    setStr(t, StrId::SetDropNoVlmSub, "Download Qwen3.5 9B or Qwen3-VL 4B from Model Library");
    setStr(t, StrId::SetDropSameAsVisionSub, "Single model does detection & translation (lowest VRAM)");
    setStr(t, StrId::SetDropDedicatedMtSplit, "Dedicated Translator (Split)");
    setStr(t, StrId::SetDropTextLlmSplit, "Text LLM Translator (Split)");
    setStr(t, StrId::SetDropVlmSplit, "VLM as Translator (Split)");
    setStr(t, StrId::SetTagLocalVlm, "Local VLM");
    setStr(t, StrId::SetTagSplitTranslator, "Split Translator");
    setStr(t, StrId::SetHwProbing, "Probing compute hardware...");
    setStr(t, StrId::SetHwGpuNone, "GPU: None");
    setStr(t, StrId::SetHwNpuNone, "NPU: Not detected");
    setStr(t, StrId::SetHwNeedsNpuRuntime, "needs NPU runtime");
    setStr(t, StrId::SetHwModeCpuNote, "Pure CPU mode: passes --device none -ngl 0 --no-mmproj-offload (0 VRAM used)");
    setStr(t, StrId::SetHwModeNpuMissing, "No NPU backend in current runtime; set an NPU runtime in Advanced or falls back to CPU");
    setStr(t, StrId::SetHwModeNpuNote, "Offloads inference to detected NPU device (or custom Device Override below)");
    setStr(t, StrId::SetHwModeGpuOk, "Offloads model & vision projector to GPU for minimum hover latency");
    setStr(t, StrId::SetHwModeGpuMissing, "No GPU device reported by current runtime (safe CPU fallback)");
    setStr(t, StrId::SetHwModeAutoNote, "Auto selects GPU if available, otherwise NPU, otherwise pure CPU");
    setStr(t, StrId::SetStatusScanningExt, "Scanning Ollama (11434) & LM Studio (1234)...");
    setStr(t, StrId::SetStatusDetectedFmt, "Detected {0}");
    setStr(t, StrId::SetStatusNoExtFound, "No running Ollama / LM Studio server found");
    setStr(t, StrId::SetStatusTestingBuiltin, "Testing built-in llama-server...");
    setStr(t, StrId::SetStatusTestingExt, "Testing external server...");
    setStr(t, StrId::SetStatusTestingCloud, "Testing API connection...");
    setStr(t, StrId::SetStatusTestingFmt, "Testing {0}...");

    setStr(t, StrId::SetLibAcrossModelsFmt, "across {0} installed model(s)");
    setStr(t, StrId::SetLibFreeDiskFmt, "{0} free");
    setStr(t, StrId::SetLibRoleVlm, "VLM");
    setStr(t, StrId::SetLibRoleTranslator, "Translator");
    setStr(t, StrId::SetLibInUseActive, "In Use (Active)");
    setStr(t, StrId::SetLibInUseVision, "In Use (Vision)");
    setStr(t, StrId::SetLibInUseTranslator, "In Use (Translator)");
    setStr(t, StrId::SetLibInUseMt, "In Use (MT)");
    setStr(t, StrId::SetLibVisionTag, "vision");
    setStr(t, StrId::SetLibDiskUnit, "disk");
    setStr(t, StrId::SetLibQualShort, "Qual");
    setStr(t, StrId::SetLibSpdShort, "Spd");
    setStr(t, StrId::SetLibOnDiskFmt, "On disk \xC2\xB7 {0}");
    setStr(t, StrId::SetLibIncludeVisionFmt, "Include Vision projector ({0} \xC2\xB7 {1})");
    setStr(t, StrId::SetMarketEnterRepoHint, "Enter a repo ID (e.g. unsloth/Qwen3.5-9B-GGUF) or search keyword");
    setStr(t, StrId::SetMarketSearching, "Searching Hugging Face for GGUF models...");
    setStr(t, StrId::SetMarketFoundReposFmt, "Found {0} GGUF repositories — pick one to inspect");
    setStr(t, StrId::SetMarketFetchingFilesFmt, "Fetching GGUF files for {0}...");
    setStr(t, StrId::SetMarketFoundQuantsFmt, "Found {0} GGUF quantization(s)");

    setStr(t, StrId::ModelBadgeRecommended, "Recommended");
    setStr(t, StrId::ModelBadgeBestTranslator, "Best Translator");
    setStr(t, StrId::ModelBadgeFastVision, "Fast Vision");
    setStr(t, StrId::ModelBadgeUltraLightMt, "Ultra-Light MT");
    setStr(t, StrId::ModelBadgeBalancedLight, "Balanced Light");
    setStr(t, StrId::ModelBadgeDeepContext, "Deep Context");
    setStr(t, StrId::ModelBadgeHighQuality, "High Quality");
    setStr(t, StrId::ModelBadgeUltraLight, "Ultra-Light");
    setStr(t, StrId::ModelBadgeFlagshipMoe, "Flagship MoE");
    setStr(t, StrId::ModelBadgeFlagshipMt, "Flagship MT");
    setStr(t, StrId::ModelDescQwen35_9B, "Pareto all-in-one champion: fluent multilingual translation + crisp visual OCR in one model.");
    setStr(t, StrId::ModelDescHyMt3_7B, "SOTA 102-language translator with exact [[highlight]] support; pairs great with Qwen3-VL 4B.");
    setStr(t, StrId::ModelDescQwen3Vl_4B, "Proven ultra-accurate word/sentence detector; ideal Vision front-end paired with Hy-MT3.");
    setStr(t, StrId::ModelDescHyMt3_1_8B, "Beats commercial translation APIs in just 1.3 GB! Effortless low-VRAM Split upgrade.");
    setStr(t, StrId::ModelDescQwen35_4B, "Next-gen native VLM upgrade over Qwen3-VL 4B with smoother translation at ~4 GB VRAM.");
    setStr(t, StrId::ModelDescQwen3_14B, "Generalist 14B multilingual LLM for idiomatic nuance, slang, and rich contextual notes.");
    setStr(t, StrId::ModelDescGemma4_12B, "Tiny 167 MB vision tower with strong UI/handwriting reading and natural phrasing.");
    setStr(t, StrId::ModelDescQwen35_2B, "Smallest native VLM for 4 GB laptops or featherweight Vision detection in Split mode.");
    setStr(t, StrId::ModelDescGemma4_26B, "26B MoE with 4B active params: flagship vision & translation at 4B speed on RTX 3090/4090.");
    setStr(t, StrId::ModelDescHyMt3_30B, "Flagship 30B MoE dedicated translator (3B active) for near-instant studio-grade fluency.");

    setStr(t, StrId::CueAdvDevice, "Auto (e.g. Vulkan0, CUDA0, HTP0)");
    setStr(t, StrId::CueAdvCpuThreads, "0 = Auto");
    setStr(t, StrId::CueAdvHfToken, "Optional (for gated HF repos)");
    setStr(t, StrId::CueExtTransEp, "Optional (leave blank to share primary URL)");
    setStr(t, StrId::CueExtTransModel, "Optional split translator model");
    setStr(t, StrId::CueOptional, "Optional");
    setStr(t, StrId::CueMarketQuery, "e.g. tencent/Hy-MT3-7B-GGUF or unsloth/Qwen3.5-9B-GGUF");
    setStr(t, StrId::CueManualName, "Display name (optional)");
    setStr(t, StrId::CueManualModelPath, "Path to .gguf model file");
    setStr(t, StrId::CueManualMmprojPath, "Optional path to mmproj .gguf for Vision");
    setStr(t, StrId::BrowseTitleLlamaExe, "Select llama-server.exe");
    setStr(t, StrId::BrowseTitleDict, "Add Offline Dictionary");
    setStr(t, StrId::BrowseTitleGguf, "Select Local GGUF Model");
    setStr(t, StrId::BrowseTitleMmproj, "Select mmproj Vision File");

    setStr(t, StrId::DlgDictTitle, "Download Offline Dictionaries");
    setStr(t, StrId::DlgDictSub, "Choose source and target languages to browse & download open-source dictionaries.");
    setStr(t, StrId::DlgDictSourceLang, "Source Language");
    setStr(t, StrId::DlgDictTargetLang, "Target Language");
    setStr(t, StrId::DlgDictAllLanguages, "All Languages");
    setStr(t, StrId::DlgDictSearchCue, "Filter by name or language...");
    setStr(t, StrId::DlgDictSwapTip, "Swap");
    setStr(t, StrId::DlgDictCatalogCountFmt, "{0} dictionaries");
    setStr(t, StrId::DlgDictLoadingMore, "Loading full FreeDict catalog...");
    setStr(t, StrId::DlgDictEmptyTitle, "No direct offline dictionary for this language pair");
    setStr(t, StrId::DlgDictEmptyHint, "HoverDict's AI translates any language pair automatically, or click Show All to browse pivot dictionaries.");
    setStr(t, StrId::DlgDictShowAllBtn, "Show All");
    setStr(t, StrId::DlgDictImportLocalBtn, "Import Local File...");
    setStr(t, StrId::SetBtnBrowseDicts, "Download Dictionaries...");
    setStr(t, StrId::SetDictBrowseCardSub, "Browse 300+ open-source dictionaries by source & target language (ECDICT, CC-CEDICT, FreeDict).");
    setStr(t, StrId::DictStageDownloading, "Downloading...");
    setStr(t, StrId::DictStageExtracting, "Extracting...");
    setStr(t, StrId::DictStageIndexing, "Building index...");
    return t;
}

LangTable buildZhHans() {
    LangTable t = buildEn();
    setStr(t, StrId::Ok, "确定");
    setStr(t, StrId::Cancel, "取消");
    setStr(t, StrId::SaveAndApply, "保存并应用");
    setStr(t, StrId::Apply, "应用");
    setStr(t, StrId::Close, "关闭");
    setStr(t, StrId::Back, "上一步");
    setStr(t, StrId::Next, "下一步");
    setStr(t, StrId::Skip, "跳过");
    setStr(t, StrId::SkipForNow, "暂时跳过");
    setStr(t, StrId::Done, "完成");
    setStr(t, StrId::Finish, "完成设置");
    setStr(t, StrId::Download, "下载");
    setStr(t, StrId::Downloading, "下载中...");
    setStr(t, StrId::Installed, "已安装");
    setStr(t, StrId::Delete, "删除");
    setStr(t, StrId::Remove, "移除");
    setStr(t, StrId::Browse, "浏览...");
    setStr(t, StrId::Select, "选择");
    setStr(t, StrId::Copy, "复制");
    setStr(t, StrId::Copied, "已复制");
    setStr(t, StrId::Retry, "重试");
    setStr(t, StrId::Lookup, "查询");
    setStr(t, StrId::Translate, "翻译");
    setStr(t, StrId::Settings, "设置");
    setStr(t, StrId::SetupGuide, "新手引导");
    setStr(t, StrId::Auto, "自动");
    setStr(t, StrId::Dark, "深色");
    setStr(t, StrId::Light, "浅色");
    setStr(t, StrId::On, "开");
    setStr(t, StrId::Off, "关");
    setStr(t, StrId::Active, "使用中");
    setStr(t, StrId::Unsaved, "未保存");
    setStr(t, StrId::InEffect, "当前生效");
    setStr(t, StrId::Busy, "忙碌中...");
    setStr(t, StrId::Available, "可下载");

    setStr(t, StrId::TrayOpenMain, "打开 HoverDict");
    setStr(t, StrId::TrayEnabledFmt, "已启用 (按住 {0} {1}ms)");
    setStr(t, StrId::TrayAutoRead, "悬停时自动朗读");
    setStr(t, StrId::TrayPreviewPopup, "预览取词卡片...");
    setStr(t, StrId::TrayImportDict, "导入词典 (.hdict / .ifo / .mdx)...");
    setStr(t, StrId::TraySetupGuide, "初始设置引导...");
    setStr(t, StrId::TraySettings, "设置...");
    setStr(t, StrId::TrayOpenConfig, "打开 config.json");
    setStr(t, StrId::TrayQuit, "退出 HoverDict");
    setStr(t, StrId::TrayPausedTag, "[已暂停]");

    setStr(t, StrId::PopupNotFoundFetching, "本地词典未收录该词，正在获取 AI 语境释义…");
    setStr(t, StrId::PopupNotFound, "本地词典未收录该词");
    setStr(t, StrId::PopupAiHeader, "语境与整句翻译");
    setStr(t, StrId::PopupAiContextHeader, "语境释义");
    setStr(t, StrId::PopupFallbackLoading, "正在使用 AI 视觉识别词汇与语境…");
    setStr(t, StrId::PopupFallbackFailed, "无法识别光标处词汇（AI 不可用）");
    setStr(t, StrId::PopupFallbackTitle, "正在识别…");

    setStr(t, StrId::MainSearchCue, "输入单词或句子进行查词 / 翻译...");
    setStr(t, StrId::MainHoverPaused, "取词：已暂停");
    setStr(t, StrId::MainHoverActiveFmt, "取词：{0} · {1}ms");
    setStr(t, StrId::MainTipHoverActive, "屏幕取词已开启（点击暂停）");
    setStr(t, StrId::MainTipHoverPaused, "屏幕取词已暂停（点击恢复）");
    setStr(t, StrId::MainStatusDictFmt, "离线词典：{0} 词条   ·   AI：{1}");
    setStr(t, StrId::MainStatusHoldFmt, "在屏幕任意词语上按住 {0}（{1} ms）即可取词，或在上方输入查询。");
    setStr(t, StrId::MainPreviewPopup, "预览弹窗");
    setStr(t, StrId::MainSandboxHeaderFmt, "在此处体验悬停取词  ·  按住 {0}");
    setStr(t, StrId::MainQuickExamples, "快速查词示例");
    setStr(t, StrId::MainRecent, "最近查询");
    setStr(t, StrId::MainWordAiBadge, "AI 释义");
    setStr(t, StrId::MainWordMissingLoading, "本地词典未收录该词，正在获取 AI 语境释义…");
    setStr(t, StrId::MainWordMissingHint, "本地词典未收录该词 — 按 Enter 或点击查询获取 AI 释义。");
    setStr(t, StrId::MainAiCardLoadingTitle, "AI 语境与翻译");
    setStr(t, StrId::MainAiAnalyzingFmt, "正在使用 {0} 分析...");
    setStr(t, StrId::MainAiWordHeader, "语境与例句翻译");
    setStr(t, StrId::MainAiSentenceHeader, "整句翻译");
    setStr(t, StrId::MainAiUnavailable, "AI 翻译暂不可用");
    setStr(t, StrId::MainSentencePressEnter, "按 Enter 或点击“翻译”按钮翻译整句。");
    setStr(t, StrId::MainNotePrefix, "注 · ");
    setStr(t, StrId::MainSetupBannerTitle, "完成离线词典与 AI 模型设置");
    setStr(t, StrId::MainSetupBannerBody, "下载离线词典实现瞬时查词，配置本地或云端 AI 模型开启语境翻译与全语种识别。");
    setStr(t, StrId::MainOpenSetupBtn, "打开引导");

    setStr(t, StrId::SetWindowTitle, "HoverDict 设置");
    setStr(t, StrId::SetTabAiSetup, "AI 配置");
    setStr(t, StrId::SetTabModelLibrary, "模型库");
    setStr(t, StrId::SetTabGeneral, "常规与语言");
    setStr(t, StrId::SetTabDictionaries, "离线词典");
    setStr(t, StrId::SetLocalStorage, "本地存储");
    setStr(t, StrId::SetModelSingular, "个模型");
    setStr(t, StrId::SetModelPlural, "个模型");
    setStr(t, StrId::SetHdrAiTitle, "AI 配置与当前引擎");
    setStr(t, StrId::SetHdrAiSub, "选择唯一的 AI 来源、当前本地模型与硬件加速方式");
    setStr(t, StrId::SetHdrLibTitle, "模型库与下载");
    setStr(t, StrId::SetHdrLibSub, "下载 GGUF 模型、查看磁盘占用并管理本地文件");
    setStr(t, StrId::SetHdrGenTitle, "常规、外观与语言");
    setStr(t, StrId::SetHdrGenSub, "取词快捷键、启动选项、界面语言、优先取词语言、翻译目标与发音设置");
    setStr(t, StrId::SetHdrDictTitle, "离线词典管理");
    setStr(t, StrId::SetHdrDictSub, "支持毫秒级本地查词（.hdict、StarDict .ifo、MDict .mdx）");
    setStr(t, StrId::SetBtnAdvanced, "高级设置...");
    setStr(t, StrId::SetBtnAddLocal, "+ 添加本地...");
    setStr(t, StrId::SetBtnOpenFolder, "打开目录");
    setStr(t, StrId::SetBtnAddDict, "+ 导入词典");
    setStr(t, StrId::SetPendingFmt, "待生效：{0}");

    setStr(t, StrId::SetSecAiProvider, "AI 来源（同时仅启用一项）");
    setStr(t, StrId::SetProvBuiltinTitle, "内置本地引擎 (llama.cpp)");
    setStr(t, StrId::SetProvBuiltinSub, "官方内置推理 · 直接运行模型库中的 GGUF 模型");
    setStr(t, StrId::SetProvExternalTitle, "外部本地服务 (Ollama / LM Studio)");
    setStr(t, StrId::SetProvExternalSub, "连接本机 Ollama (11434) 或 LM Studio 服务");
    setStr(t, StrId::SetProvCloudTitle, "自定义 / 云端 API");
    setStr(t, StrId::SetProvCloudSub, "OpenAI、Gemini、DeepSeek 或任意兼容接口");
    setStr(t, StrId::SetProvOffTitle, "仅离线词典");
    setStr(t, StrId::SetProvOffSub, "仅使用本地离线词典 · 零显存与网络开销");
    setStr(t, StrId::SetSecBuiltinCfg, "内置本地引擎 (LLAMA.CPP) 配置");
    setStr(t, StrId::SetLblVisionModel, "取词与视觉识别模型 (Vision)");
    setStr(t, StrId::SetLblTranslateModel, "翻译模型");
    setStr(t, StrId::SetNoVisionInstalled, "尚未安装视觉模型");
    setStr(t, StrId::SetDownloadFromLibHint, "请前往模型库下载视觉模型");
    setStr(t, StrId::SetSameAsVision, "与视觉模型相同（一体化）");
    setStr(t, StrId::SetSingleModelSub, "单模型同时完成识别与翻译");
    setStr(t, StrId::SetLblHwAccel, "硬件加速");
    setStr(t, StrId::SetAccelCpuOnly, "仅 CPU");
    setStr(t, StrId::SetBtnTestConn, "测试连接");
    setStr(t, StrId::SetBtnDownloadModels, "下载模型 →");
    setStr(t, StrId::SetSecExternalCfg, "外部本地服务配置 (OLLAMA / LM STUDIO)");
    setStr(t, StrId::SetBtnAutoDetect, "自动检测服务");
    setStr(t, StrId::SetLblPrimaryEp, "主接口 URL (OpenAI 兼容 /v1/chat/completions)");
    setStr(t, StrId::SetLblPrimaryModel, "主模型名称");
    setStr(t, StrId::SetLblSplitTransEp, "独立翻译接口 URL（可选）");
    setStr(t, StrId::SetLblSplitTransModel, "独立翻译模型（可选）");
    setStr(t, StrId::SetLblLocalApiKey, "本地 API 密钥（可选）");
    setStr(t, StrId::SetExtStopNote, "启用外部本地服务时，内置 llama-server 将自动停止");
    setStr(t, StrId::SetSecCloudCfg, "自定义 / 云端 API 配置 (OPENAI 兼容)");
    setStr(t, StrId::SetLblCloudEp, "API 接口地址");
    setStr(t, StrId::SetLblModelName, "模型名称");
    setStr(t, StrId::SetLblApiKey, "API 密钥");
    setStr(t, StrId::SetCloudStopNote, "启用云端 API 时，内置 llama-server 将自动停止");
    setStr(t, StrId::SetSecOfflineMode, "纯离线词典模式");
    setStr(t, StrId::SetOfflineModeDesc, "已禁用 AI 语境识别与整句翻译。HoverDict 仅使用离线词典，不占用 GPU、NPU 或网络。");

    setStr(t, StrId::SetSecLocalModelStorage, "本地模型存储");
    setStr(t, StrId::SetSubTabInstalledFmt, "已安装 ({0})");
    setStr(t, StrId::SetSubTabOfficial, "官方推荐");
    setStr(t, StrId::SetSubTabHuggingFace, "Hugging Face");
    setStr(t, StrId::SetSecInstalledModels, "已安装的 GGUF 模型");
    setStr(t, StrId::SetSelectActiveHint, "在“AI 配置”中选择启用的模型");
    setStr(t, StrId::SetNoModelsInstalled, "尚未安装本地 GGUF 模型。请切换至上方“官方推荐”或“Hugging Face”下载。");
    setStr(t, StrId::SetSecOfficialCatalog, "官方精选推荐模型");
    setStr(t, StrId::SetOfficialCatalogSub, "适配内置 llama.cpp 的精选 GGUF 模型（在 AI 配置中启用）");
    setStr(t, StrId::SetFilterAll, "全部模型");
    setStr(t, StrId::SetFilterVision, "视觉模型");
    setStr(t, StrId::SetFilterTranslators, "专用翻译");
    setStr(t, StrId::SetSecHfMarket, "从 HUGGING FACE 市场下载");
    setStr(t, StrId::SetHfMarketSub, "输入仓库 ID (owner/repo 或 owner/repo:Q4_K_M)、粘贴链接或输入关键词搜索");
    setStr(t, StrId::SetBtnLookup, "查找");
    setStr(t, StrId::SetBtnLookingUp, "查找中...");
    setStr(t, StrId::SetBtnDownloadSelectedFmt, "下载所选 ({0})");
    setStr(t, StrId::SetToggleDedicatedMt, "使用专用翻译提示词模式（推荐 Hy-MT / TranslateGemma）");

    setStr(t, StrId::SetSecHoverTrigger, "悬停取词触发");
    setStr(t, StrId::SetLblHoldShortcut, "按住快捷键");
    setStr(t, StrId::SetLblHoldDelay, "按住时长");
    setStr(t, StrId::SetTogglePrefetchTitle, "按下即后台预取");
    setStr(t, StrId::SetTogglePrefetchSub, "组合键按下时静默截屏识别，到达时长后零延迟弹窗");
    setStr(t, StrId::SetSecStartup, "启动选项");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "开机自动启动");
    setStr(t, StrId::SetToggleLaunchStartupSub, "登录 Windows 时自动启动 HoverDict");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "启动时最小化到系统托盘");
    setStr(t, StrId::SetToggleStartMinimizedSub, "启动时不弹出主窗口，静默驻留托盘并保持悬停取词就绪");
    setStr(t, StrId::SetSecAppearanceLang, "外观与语言");
    setStr(t, StrId::SetLblTheme, "界面主题");
    setStr(t, StrId::SetLblUiLanguage, "界面语言");
    setStr(t, StrId::SetLblSourceLanguages, "优先取词语言（多选）");
    setStr(t, StrId::SetSourceLangHint, "用于优先加速取词；未勾选的其他语言也会自动回退到 AI 识别并释义。");
    setStr(t, StrId::SetLblTargetLanguage, "翻译为");
    setStr(t, StrId::SetToggleAutoDismiss, "鼠标移开后自动隐藏弹窗");
    setStr(t, StrId::SetSecPronunciation, "发音与朗读 (TTS)");
    setStr(t, StrId::SetToggleAutoRead, "悬停取词时自动朗读单词");
    setStr(t, StrId::SetLblVoiceAccent, "英语口音偏好");
    setStr(t, StrId::SetAccentUs, "美式英语");
    setStr(t, StrId::SetAccentUk, "英式英语");
    setStr(t, StrId::SetBtnRunSetupGuide, "重新运行初始引导...");

    setStr(t, StrId::SetSecDictPriority, "词典优先级（自上而下）");
    setStr(t, StrId::SetNoDictsConfigured, "尚未配置离线词典");
    setStr(t, StrId::SetBtnMoveUp, "上移");
    setStr(t, StrId::SetBtnMoveDown, "下移");
    setStr(t, StrId::SetSecDictDownload, "下载开源离线词典");
    setStr(t, StrId::SetDictDownloadSub, "一键下载并转换至 dicts/ 目录，即刻生效");
    setStr(t, StrId::SetDictInstalledBadge, "已安装 ✓");

    setStr(t, StrId::DlgAdvTitle, "高级 AI 与运行时设置");
    setStr(t, StrId::DlgAdvSecRuntime, "内置 LLAMA.CPP 加速与运行时");
    setStr(t, StrId::DlgAdvLblGpuLayers, "GPU 层数 (-ngl)");
    setStr(t, StrId::DlgAdvLblCtxSize, "上下文长度 (-c)");
    setStr(t, StrId::DlgAdvLblVisionPort, "视觉端口");
    setStr(t, StrId::DlgAdvLblTransPort, "翻译端口");
    setStr(t, StrId::DlgAdvLblDevice, "指定设备 (--device)");
    setStr(t, StrId::DlgAdvLblFlashAttn, "Flash Attention");
    setStr(t, StrId::DlgAdvLblCpuThreads, "CPU 线程数");
    setStr(t, StrId::DlgAdvLblServerExe, "内置运行时路径 (llama-server.exe)");
    setStr(t, StrId::DlgAdvSecVisionNet, "视觉与网络");
    setStr(t, StrId::DlgAdvToggleVision, "发送光标区域截图以校验 OCR、公式、代码及回退语种");
    setStr(t, StrId::DlgAdvLblTimeout, "超时");
    setStr(t, StrId::DlgAdvSecHfDownloads, "HUGGING FACE 下载配置");
    setStr(t, StrId::DlgAdvLblHfMirror, "下载镜像地址");
    setStr(t, StrId::DlgAdvLblHfToken, "HF 访问令牌（可选）");
    setStr(t, StrId::DlgAdvBtnTestActive, "测试当前服务");
    setStr(t, StrId::DlgManualTitle, "添加本地 GGUF 模型");
    setStr(t, StrId::DlgManualLblName, "显示名称（可选）");
    setStr(t, StrId::DlgManualLblModelFile, "模型 GGUF 文件 *");
    setStr(t, StrId::DlgManualLblMmproj, "视觉投影器 (mmproj.gguf，视觉模型需提供)");
    setStr(t, StrId::DlgManualRoleVlm, "视觉 + 翻译 (VLM)");
    setStr(t, StrId::DlgManualRoleTrans, "仅翻译模型");
    setStr(t, StrId::DlgManualBtnAdd, "添加模型");
    setStr(t, StrId::DlgDelTitle, "删除模型");
    setStr(t, StrId::DlgDelMsgFmt, "确定移除“{0}”？删除磁盘上的 GGUF 文件将释放 {1}。");
    setStr(t, StrId::DlgDelBtnFiles, "删除文件");
    setStr(t, StrId::DlgDelBtnUnlink, "仅取消关联");

    setStr(t, StrId::OnbWindowTitle, "HoverDict 快速初始化");
    setStr(t, StrId::OnbWelcomeTitle, "欢迎使用 HoverDict");
    setStr(t, StrId::OnbStep1Name, "1. 语言");
    setStr(t, StrId::OnbStep2Name, "2. 词典");
    setStr(t, StrId::OnbStep3Name, "3. 模型");
    setStr(t, StrId::OnbStep4Name, "4. 开始");
    setStr(t, StrId::OnbStep1Title, "选择您的语言偏好");
    setStr(t, StrId::OnbStep1Sub, "多选您常阅读的源语言，并选择翻译目标语言。");
    setStr(t, StrId::OnbStep1SourceLbl, "主要阅读 / 取词语言（可多选）");
    setStr(t, StrId::OnbStep1SourceHint, "仅作为快速取词的优先级提示；未勾选的语种（如阿拉伯语）仍会自动通过 AI 识别并解释。");
    setStr(t, StrId::OnbStep1TargetLbl, "翻译为");
    setStr(t, StrId::OnbStep1TargetHint, "释义与整句翻译将以该语言呈现。");
    setStr(t, StrId::OnbStep2Title, "下载离线词典");
    setStr(t, StrId::OnbStep2Sub, "离线词典可在 AI 分析完成前提供 <1ms 的瞬时释义卡片。");
    setStr(t, StrId::OnbStep2InstalledTitle, "已安装的词典");
    setStr(t, StrId::OnbStep2RecommendedTitle, "推荐下载");
    setStr(t, StrId::OnbStep2ImportBtn, "导入本地词典...");
    setStr(t, StrId::OnbStep2NoDictTip, "您也可以暂时跳过此步仅使用 AI，或稍后在“设置 → 离线词典”中下载。");
    setStr(t, StrId::OnbStep3Title, "配置 AI 视觉与翻译模型");
    setStr(t, StrId::OnbStep3Sub, "AI 可处理语境整句翻译、混合语言、数学公式/代码环境以及全语种视觉回退识别。");
    setStr(t, StrId::OnbStep3InstalledTitle, "已就绪的本地模型");
    setStr(t, StrId::OnbStep3RecommendedTitle, "推荐下载的本地视觉模型");
    setStr(t, StrId::OnbStep3AltTitle, "其他方式");
    setStr(t, StrId::OnbStep3UseCloudOrOllama, "使用 Ollama / 云端 API（稍后在设置中填写）");
    setStr(t, StrId::OnbStep3UseOfflineOnly, "仅使用离线词典（暂不启用 AI）");
    setStr(t, StrId::OnbStep4Title, "一切就绪！");
    setStr(t, StrId::OnbStep4Sub, "快速了解 HoverDict 的核心用法，即刻开始全局悬停查词。");
    setStr(t, StrId::OnbTip1Title, "任意界面按住快捷键取词");
    setStr(t, StrId::OnbTip1BodyFmt, "在浏览器、PDF、代码编辑器或游戏中将鼠标移至词语并按住 {0}（{1} ms）。");
    setStr(t, StrId::OnbTip2Title, "多语种优先 + 全语种 AI 回退");
    setStr(t, StrId::OnbTip2Body, "已选语言极速取词；遇到未选语种、公式或复杂排版时自动调用 AI 视觉识别并平滑加载。");
    setStr(t, StrId::OnbTip3Title, "随时在托盘与设置中调整");
    setStr(t, StrId::OnbTip3Body, "点击系统托盘的 HoverDict 图标即可打开主窗口查词、管理词典/模型，或在设置中切换界面语言。");
    setStr(t, StrId::OnbBtnStart, "开始使用 HoverDict");
    setStr(t, StrId::OnbStep2BrowseAllBtn, "按源语言 / 目标语言浏览全部词典...");

    setStr(t, StrId::SetFooterDefaultTip, "修改将在点击“保存并应用”后生效");
    setStr(t, StrId::SetFooterSaved, "设置已保存并应用");
    setStr(t, StrId::SetFooterDownloadingFmt, "正在下载 {0}  {1}%");
    setStr(t, StrId::SetFooterRemovingFmt, "正在移除 {0}...");
    setStr(t, StrId::SetFooterDownloadedModelFmt, "已下载 {0} — 请在“AI 配置”中选用");
    setStr(t, StrId::SetFooterDownloadCancelled, "已取消下载");
    setStr(t, StrId::SetFooterDownloadFailedFmt, "下载失败：{0}");
    setStr(t, StrId::SetFooterDeletedFreedFmt, "已删除 {0}（释放 {1}）");
    setStr(t, StrId::SetFooterRemovedFromLibFmt, "已从模型库移除 {0}");
    setStr(t, StrId::SetFooterDeleteFailedFmt, "删除失败：{0}");
    setStr(t, StrId::SetFooterAddedManual, "已添加至模型库 — 可随时在“AI 配置”中选用");
    setStr(t, StrId::SetPipeOffline, "仅离线词典（零显存 / 零网络）");
    setStr(t, StrId::SetPipeNotConfigured, "未配置");
    setStr(t, StrId::SetPipeNoModelSet, "未指定模型");
    setStr(t, StrId::SetPipeNoModelInstalled, "尚未安装模型");
    setStr(t, StrId::SetPipeNoVisionInstalled, "尚未安装视觉模型");
    setStr(t, StrId::SetPipeSplitTag, "分离模式");
    setStr(t, StrId::SetPipeBuiltinName, "内置 llama.cpp");

    setStr(t, StrId::SetDropVisionTranslateTag, "视觉 + 翻译");
    setStr(t, StrId::SetDropNoVlmTitle, "尚未安装视觉 (VLM) 模型");
    setStr(t, StrId::SetDropNoVlmSub, "请前往“模型库”下载 Qwen3.5 9B 或 Qwen3-VL 4B");
    setStr(t, StrId::SetDropSameAsVisionSub, "单模型同时完成视觉取词与翻译（显存占用最低）");
    setStr(t, StrId::SetDropDedicatedMtSplit, "专用翻译模型（分离模式）");
    setStr(t, StrId::SetDropTextLlmSplit, "纯文本 LLM 翻译（分离模式）");
    setStr(t, StrId::SetDropVlmSplit, "VLM 兼任翻译（分离模式）");
    setStr(t, StrId::SetTagLocalVlm, "本地视觉模型");
    setStr(t, StrId::SetTagSplitTranslator, "分离翻译模型");
    setStr(t, StrId::SetHwProbing, "正在检测计算硬件...");
    setStr(t, StrId::SetHwGpuNone, "GPU：未检测到");
    setStr(t, StrId::SetHwNpuNone, "NPU：未检测到");
    setStr(t, StrId::SetHwNeedsNpuRuntime, "需要 NPU 运行时");
    setStr(t, StrId::SetHwModeCpuNote, "纯 CPU 模式：传递 --device none -ngl 0 --no-mmproj-offload（零显存占用）");
    setStr(t, StrId::SetHwModeNpuMissing, "当前运行时不含 NPU 后端；请在下方指定 NPU 运行时，否则将自动回退至 CPU");
    setStr(t, StrId::SetHwModeNpuNote, "将推理卸载至已检测到的 NPU 设备（或下方自定义的设备覆盖）");
    setStr(t, StrId::SetHwModeGpuOk, "将模型与视觉投影器卸载至 GPU，实现最低悬停延迟");
    setStr(t, StrId::SetHwModeGpuMissing, "当前 llama-server 未检测到 GPU 设备（将安全回退至 CPU）");
    setStr(t, StrId::SetHwModeAutoNote, "自动模式优先选用 GPU，其次 NPU，否则回退至纯 CPU");
    setStr(t, StrId::SetStatusScanningExt, "正在扫描 Ollama (11434) 与 LM Studio (1234)...");
    setStr(t, StrId::SetStatusDetectedFmt, "已检测到 {0}");
    setStr(t, StrId::SetStatusNoExtFound, "未检测到正在运行的 Ollama / LM Studio 服务");
    setStr(t, StrId::SetStatusTestingBuiltin, "正在测试内置 llama-server...");
    setStr(t, StrId::SetStatusTestingExt, "正在测试外部本地服务...");
    setStr(t, StrId::SetStatusTestingCloud, "正在测试 API 连接...");
    setStr(t, StrId::SetStatusTestingFmt, "正在测试 {0}...");

    setStr(t, StrId::SetLibAcrossModelsFmt, "共 {0} 个已安装模型");
    setStr(t, StrId::SetLibFreeDiskFmt, "磁盘可用 {0}");
    setStr(t, StrId::SetLibRoleVlm, "视觉模型");
    setStr(t, StrId::SetLibRoleTranslator, "翻译模型");
    setStr(t, StrId::SetLibInUseActive, "使用中（主模型）");
    setStr(t, StrId::SetLibInUseVision, "使用中（视觉）");
    setStr(t, StrId::SetLibInUseTranslator, "使用中（翻译）");
    setStr(t, StrId::SetLibInUseMt, "使用中（专译）");
    setStr(t, StrId::SetLibVisionTag, "视觉组件");
    setStr(t, StrId::SetLibDiskUnit, "磁盘");
    setStr(t, StrId::SetLibQualShort, "质量");
    setStr(t, StrId::SetLibSpdShort, "速度");
    setStr(t, StrId::SetLibOnDiskFmt, "已下载 \xC2\xB7 {0}");
    setStr(t, StrId::SetLibIncludeVisionFmt, "同时下载视觉投影器 ({0} \xC2\xB7 {1})");
    setStr(t, StrId::SetMarketEnterRepoHint, "请输入仓库 ID（如 unsloth/Qwen3.5-9B-GGUF）或搜索关键词");
    setStr(t, StrId::SetMarketSearching, "正在 Hugging Face 搜索 GGUF 模型...");
    setStr(t, StrId::SetMarketFoundReposFmt, "找到 {0} 个 GGUF 仓库 — 点击任意一项查看量化文件");
    setStr(t, StrId::SetMarketFetchingFilesFmt, "正在获取 {0} 的 GGUF 文件列表...");
    setStr(t, StrId::SetMarketFoundQuantsFmt, "找到 {0} 个 GGUF 量化版本");

    setStr(t, StrId::ModelBadgeRecommended, "综合推荐");
    setStr(t, StrId::ModelBadgeBestTranslator, "最佳翻译");
    setStr(t, StrId::ModelBadgeFastVision, "极速视觉");
    setStr(t, StrId::ModelBadgeUltraLightMt, "超轻翻译");
    setStr(t, StrId::ModelBadgeBalancedLight, "轻量均衡");
    setStr(t, StrId::ModelBadgeDeepContext, "深度语境");
    setStr(t, StrId::ModelBadgeHighQuality, "高质全能");
    setStr(t, StrId::ModelBadgeUltraLight, "超轻量级");
    setStr(t, StrId::ModelBadgeFlagshipMoe, "旗舰 MoE");
    setStr(t, StrId::ModelBadgeFlagshipMt, "旗舰专译");
    setStr(t, StrId::ModelDescQwen35_9B, "帕累托全能首选：单模型兼顾流畅多语翻译与精准视觉取词识别。");
    setStr(t, StrId::ModelDescHyMt3_7B, "顶尖 102 语种专用翻译模型，精准支持高亮对齐；推荐搭配 Qwen3-VL 4B。");
    setStr(t, StrId::ModelDescQwen3Vl_4B, "成熟稳定的超准词句定位视觉模型；分离模式下搭配 Hy-MT3 的理想前端。");
    setStr(t, StrId::ModelDescHyMt3_1_8B, "仅 1.3 GB 即可媲美商业翻译 API，低显存设备分离模式的超值升级。");
    setStr(t, StrId::ModelDescQwen35_4B, "新一代原生视觉模型，约 4 GB 显存下比 Qwen3-VL 4B 译文更自然流畅。");
    setStr(t, StrId::ModelDescQwen3_14B, "14B 通用多语大模型，擅长地道表达、俚语与深度语境注解。");
    setStr(t, StrId::ModelDescGemma4_12B, "仅 167 MB 轻量视觉编码器，界面/手写体识别强且措辞自然。");
    setStr(t, StrId::ModelDescQwen35_2B, "极简原生视觉模型，适合 4 GB 轻薄本或分离模式下的超轻视觉前端。");
    setStr(t, StrId::ModelDescGemma4_26B, "26B MoE（4B 激活参数）：在 RTX 3090/4090 上以 4B 速度提供旗舰级视觉与翻译。");
    setStr(t, StrId::ModelDescHyMt3_30B, "旗舰 30B MoE 专用翻译模型（3B 激活），近乎即时的专业级流畅译文。");

    setStr(t, StrId::CueAdvDevice, "自动（如 Vulkan0、CUDA0、HTP0）");
    setStr(t, StrId::CueAdvCpuThreads, "0 = 自动");
    setStr(t, StrId::CueAdvHfToken, "可选（用于受限 Hugging Face 仓库）");
    setStr(t, StrId::CueExtTransEp, "可选（留空则共用主接口地址）");
    setStr(t, StrId::CueExtTransModel, "可选的分离翻译模型名称");
    setStr(t, StrId::CueOptional, "可选");
    setStr(t, StrId::CueMarketQuery, "如 tencent/Hy-MT3-7B-GGUF 或 unsloth/Qwen3.5-9B-GGUF");
    setStr(t, StrId::CueManualName, "显示名称（可选）");
    setStr(t, StrId::CueManualModelPath, ".gguf 模型文件路径");
    setStr(t, StrId::CueManualMmprojPath, "可选的视觉 mmproj .gguf 文件路径");
    setStr(t, StrId::BrowseTitleLlamaExe, "选择 llama-server.exe");
    setStr(t, StrId::BrowseTitleDict, "添加离线词典");
    setStr(t, StrId::BrowseTitleGguf, "选择本地 GGUF 模型");
    setStr(t, StrId::BrowseTitleMmproj, "选择 mmproj 视觉文件");

    setStr(t, StrId::DlgDictTitle, "下载离线词典");
    setStr(t, StrId::DlgDictSub, "选择源语言与目标语言，浏览并一键下载开源离线词典。");
    setStr(t, StrId::DlgDictSourceLang, "源语言（查询词）");
    setStr(t, StrId::DlgDictTargetLang, "目标语言（释义）");
    setStr(t, StrId::DlgDictAllLanguages, "全部语言");
    setStr(t, StrId::DlgDictSearchCue, "按词典名或语言筛选...");
    setStr(t, StrId::DlgDictSwapTip, "互换");
    setStr(t, StrId::DlgDictCatalogCountFmt, "共 {0} 部开源词典");
    setStr(t, StrId::DlgDictLoadingMore, "正在加载完整 FreeDict 词典目录...");
    setStr(t, StrId::DlgDictEmptyTitle, "该语种组合暂无直接对应的开源离线词典");
    setStr(t, StrId::DlgDictEmptyHint, "HoverDict 的 AI 可直接翻译任意语言对；也可点击“显示全部”浏览经由英语等语言的双语词典。");
    setStr(t, StrId::DlgDictShowAllBtn, "显示全部");
    setStr(t, StrId::DlgDictImportLocalBtn, "导入本地词典...");
    setStr(t, StrId::SetBtnBrowseDicts, "下载在线词典...");
    setStr(t, StrId::SetDictBrowseCardSub, "按源语言与目标语言浏览 300+ 开源双语词典（ECDICT、CC-CEDICT、FreeDict）。");
    setStr(t, StrId::DictStageDownloading, "正在下载...");
    setStr(t, StrId::DictStageExtracting, "正在解压...");
    setStr(t, StrId::DictStageIndexing, "正在构建索引...");
    return t;
}

LangTable buildZhHant() {
    LangTable t = buildZhHans();
    setStr(t, StrId::Ok, "確定");
    setStr(t, StrId::SaveAndApply, "儲存並套用");
    setStr(t, StrId::Apply, "套用");
    setStr(t, StrId::Close, "關閉");
    setStr(t, StrId::Skip, "略過");
    setStr(t, StrId::SkipForNow, "暫時略過");
    setStr(t, StrId::Finish, "完成設定");
    setStr(t, StrId::Installed, "已安裝");
    setStr(t, StrId::Delete, "刪除");
    setStr(t, StrId::Browse, "瀏覽...");
    setStr(t, StrId::Select, "選擇");
    setStr(t, StrId::Copy, "複製");
    setStr(t, StrId::Copied, "已複製");
    setStr(t, StrId::Retry, "重試");
    setStr(t, StrId::Lookup, "查詢");
    setStr(t, StrId::Translate, "翻譯");
    setStr(t, StrId::Settings, "設定");
    setStr(t, StrId::SetupGuide, "新手引導");
    setStr(t, StrId::Auto, "自動");
    setStr(t, StrId::On, "開");
    setStr(t, StrId::Off, "關");
    setStr(t, StrId::Unsaved, "未儲存");
    setStr(t, StrId::InEffect, "目前生效");
    setStr(t, StrId::TrayOpenMain, "開啟 HoverDict");
    setStr(t, StrId::TrayEnabledFmt, "已啟用 (按住 {0} {1}ms)");
    setStr(t, StrId::TrayAutoRead, "懸停時自動朗讀");
    setStr(t, StrId::TrayPreviewPopup, "預覽取詞卡片...");
    setStr(t, StrId::TrayImportDict, "匯入詞典 (.hdict / .ifo / .mdx)...");
    setStr(t, StrId::TraySetupGuide, "初始設定引導...");
    setStr(t, StrId::TraySettings, "設定...");
    setStr(t, StrId::TrayOpenConfig, "開啟 config.json");
    setStr(t, StrId::TrayQuit, "結束 HoverDict");
    setStr(t, StrId::TrayPausedTag, "[已暫停]");
    setStr(t, StrId::PopupNotFoundFetching, "本機詞典未收錄此詞，正在取得 AI 語境釋義…");
    setStr(t, StrId::PopupNotFound, "本機詞典未收錄此詞");
    setStr(t, StrId::PopupAiHeader, "語境與整句翻譯");
    setStr(t, StrId::PopupAiContextHeader, "語境釋義");
    setStr(t, StrId::PopupFallbackLoading, "正在使用 AI 視覺辨識詞彙與語境…");
    setStr(t, StrId::PopupFallbackFailed, "無法辨識游標處詞彙（AI 不可用）");
    setStr(t, StrId::PopupFallbackTitle, "辨識中…");
    setStr(t, StrId::MainSearchCue, "輸入單字或句子以查詢 / 翻譯...");
    setStr(t, StrId::MainHoverPaused, "取詞：已暫停");
    setStr(t, StrId::MainHoverActiveFmt, "取詞：{0} · {1}ms");
    setStr(t, StrId::MainStatusDictFmt, "離線詞典：{0} 詞條   ·   AI：{1}");
    setStr(t, StrId::MainStatusHoldFmt, "在螢幕任意詞語上按住 {0}（{1} ms）即可取詞，或在上方輸入查詢。");
    setStr(t, StrId::MainPreviewPopup, "預覽彈窗");
    setStr(t, StrId::MainSandboxHeaderFmt, "在此處體驗懸停取詞  ·  按住 {0}");
    setStr(t, StrId::MainQuickExamples, "快速查詞範例");
    setStr(t, StrId::MainRecent, "最近查詢");
    setStr(t, StrId::MainWordAiBadge, "AI 釋義");
    setStr(t, StrId::MainAiWordHeader, "語境與例句翻譯");
    setStr(t, StrId::MainAiSentenceHeader, "整句翻譯");
    setStr(t, StrId::MainAiUnavailable, "AI 翻譯暫不可用");
    setStr(t, StrId::SetWindowTitle, "HoverDict 設定");
    setStr(t, StrId::SetTabAiSetup, "AI 設定");
    setStr(t, StrId::SetTabModelLibrary, "模型庫");
    setStr(t, StrId::SetTabGeneral, "一般與語言");
    setStr(t, StrId::SetTabDictionaries, "離線詞典");
    setStr(t, StrId::SetHdrGenTitle, "一般、外觀與語言");
    setStr(t, StrId::SetSecStartup, "啟動選項");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "開機自動啟動");
    setStr(t, StrId::SetToggleLaunchStartupSub, "登入 Windows 時自動啟動 HoverDict");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "啟動時最小化至系統匣");
    setStr(t, StrId::SetToggleStartMinimizedSub, "啟動時不彈出主視窗，靜默駐留系統匣並保持懸停取詞就緒");
    setStr(t, StrId::SetLblUiLanguage, "介面語言");
    setStr(t, StrId::SetLblSourceLanguages, "優先取詞語言（多選）");
    setStr(t, StrId::SetLblTargetLanguage, "翻譯為");
    setStr(t, StrId::OnbWindowTitle, "HoverDict 快速初始化");
    setStr(t, StrId::OnbWelcomeTitle, "歡迎使用 HoverDict");
    setStr(t, StrId::OnbStep1Name, "1. 語言");
    setStr(t, StrId::OnbStep2Name, "2. 詞典");
    setStr(t, StrId::OnbStep3Name, "3. 模型");
    setStr(t, StrId::OnbStep4Name, "4. 開始");
    setStr(t, StrId::OnbStep1Title, "選擇您的語言偏好");
    setStr(t, StrId::OnbStep1SourceLbl, "主要閱讀 / 取詞語言（可多選）");
    setStr(t, StrId::OnbStep1TargetLbl, "翻譯為");
    setStr(t, StrId::OnbStep2Title, "下載離線詞典");
    setStr(t, StrId::OnbStep3Title, "設定 AI 視覺與翻譯模型");
    setStr(t, StrId::OnbStep4Title, "一切就緒！");
    setStr(t, StrId::OnbBtnStart, "開始使用 HoverDict");
    setStr(t, StrId::OnbStep2BrowseAllBtn, "按來源語言 / 目標語言瀏覽全部詞典...");
    setStr(t, StrId::SetFooterDefaultTip, "變更將在點擊「儲存並套用」後生效");
    setStr(t, StrId::SetFooterSaved, "設定已儲存並套用");
    setStr(t, StrId::DlgDictTitle, "下載離線詞典");
    setStr(t, StrId::DlgDictSub, "選擇來源語言與目標語言，瀏覽並一鍵下載開源離線詞典。");
    setStr(t, StrId::DlgDictSourceLang, "來源語言（查詢詞）");
    setStr(t, StrId::DlgDictTargetLang, "目標語言（釋義）");
    setStr(t, StrId::DlgDictAllLanguages, "全部語言");
    setStr(t, StrId::DlgDictShowAllBtn, "顯示全部");
    setStr(t, StrId::DlgDictImportLocalBtn, "匯入本機詞典...");
    setStr(t, StrId::SetBtnBrowseDicts, "下載線上詞典...");
    setStr(t, StrId::SetLibRoleVlm, "視覺模型");
    setStr(t, StrId::SetLibRoleTranslator, "翻譯模型");
    setStr(t, StrId::SetLibQualShort, "品質");
    setStr(t, StrId::SetLibSpdShort, "速度");
    setStr(t, StrId::SetLibDiskUnit, "磁碟");
    return t;
}

LangTable buildTr() {
    LangTable t = buildEn();
    setStr(t, StrId::Ok, "Tamam");
    setStr(t, StrId::Cancel, "İptal");
    setStr(t, StrId::SaveAndApply, "Kaydet ve Uygula");
    setStr(t, StrId::Apply, "Uygula");
    setStr(t, StrId::Close, "Kapat");
    setStr(t, StrId::Back, "Geri");
    setStr(t, StrId::Next, "İleri");
    setStr(t, StrId::Skip, "Atla");
    setStr(t, StrId::SkipForNow, "Şimdilik atla");
    setStr(t, StrId::Done, "Bitti");
    setStr(t, StrId::Finish, "Bitir");
    setStr(t, StrId::Download, "İndir");
    setStr(t, StrId::Downloading, "İndiriliyor...");
    setStr(t, StrId::Installed, "Yüklü");
    setStr(t, StrId::Delete, "Sil");
    setStr(t, StrId::Remove, "Kaldır");
    setStr(t, StrId::Browse, "Gözat...");
    setStr(t, StrId::Select, "Seç");
    setStr(t, StrId::Copy, "Kopyala");
    setStr(t, StrId::Copied, "Kopyalandı");
    setStr(t, StrId::Retry, "Tekrar Dene");
    setStr(t, StrId::Lookup, "Ara");
    setStr(t, StrId::Translate, "Çevir");
    setStr(t, StrId::Settings, "Ayarlar");
    setStr(t, StrId::SetupGuide, "Kurulum Rehberi");
    setStr(t, StrId::Auto, "Otomatik");
    setStr(t, StrId::Dark, "Koyu");
    setStr(t, StrId::Light, "Açık");
    setStr(t, StrId::On, "Açık");
    setStr(t, StrId::Off, "Kapalı");
    setStr(t, StrId::Active, "AKTİF");
    setStr(t, StrId::Unsaved, "KAYDEDİLMEDİ");
    setStr(t, StrId::InEffect, "ETKİN");
    setStr(t, StrId::Busy, "Meşgul...");
    setStr(t, StrId::Available, "Mevcut");

    setStr(t, StrId::TrayOpenMain, "HoverDict'i Aç");
    setStr(t, StrId::TrayEnabledFmt, "Etkin ({0} basılı tut {1}ms)");
    setStr(t, StrId::TrayAutoRead, "Üzerine Gelince Otomatik Oku");
    setStr(t, StrId::TrayPreviewPopup, "Açılır Kartı Önizle...");
    setStr(t, StrId::TrayImportDict, "Sözlük İçe Aktar (.hdict / .ifo / .mdx)...");
    setStr(t, StrId::TraySetupGuide, "Kurulum Rehberi...");
    setStr(t, StrId::TraySettings, "Ayarlar...");
    setStr(t, StrId::TrayOpenConfig, "config.json Dosyasını Aç");
    setStr(t, StrId::TrayQuit, "HoverDict'ten Çık");
    setStr(t, StrId::TrayPausedTag, "[Duraklatıldı]");

    setStr(t, StrId::PopupNotFoundFetching, "Çevrimdışı sözlükte bulunamadı, yapay zeka bağlamı alınıyor...");
    setStr(t, StrId::PopupNotFound, "Çevrimdışı sözlükte bulunamadı");
    setStr(t, StrId::PopupAiHeader, "Bağlam ve Cümle Çevirisi");
    setStr(t, StrId::PopupAiContextHeader, "Bağlam Anlamı");
    setStr(t, StrId::PopupFallbackLoading, "Yapay zeka ile kelime ve bağlam tanınıyor...");
    setStr(t, StrId::PopupFallbackFailed, "İmleçteki kelime tanınamadı (AI kullanılamıyor)");
    setStr(t, StrId::PopupFallbackTitle, "Tanınıyor...");

    setStr(t, StrId::MainSearchCue, "Aramak veya çevirmek için kelime ya da cümle yazın...");
    setStr(t, StrId::MainHoverPaused, "Üzerine Gelme: Duraklatıldı");
    setStr(t, StrId::MainHoverActiveFmt, "Etkin: {0} · {1}ms");
    setStr(t, StrId::MainTipHoverActive, "Üzerine gelerek arama etkin (duraklatmak için tıklayın)");
    setStr(t, StrId::MainTipHoverPaused, "Üzerine gelerek arama duraklatıldı (devam için tıklayın)");
    setStr(t, StrId::MainStatusDictFmt, "Çevrimdışı Sözlük: {0} madde   ·   AI: {1}");
    setStr(t, StrId::MainStatusHoldFmt, "Ekrandaki herhangi bir kelimede {0} ({1} ms) basılı tutun veya yukarıya yazın.");
    setStr(t, StrId::MainPreviewPopup, "Kartı Önizle");
    setStr(t, StrId::MainSandboxHeaderFmt, "BURADA DENEYİN  ·  {0} BASILI TUTUN");
    setStr(t, StrId::MainQuickExamples, "HIZLI ÖRNEKLER");
    setStr(t, StrId::MainRecent, "SON ARAMALAR");
    setStr(t, StrId::MainWordAiBadge, "AI Açıklama");
    setStr(t, StrId::MainWordMissingLoading, "Çevrimdışı sözlükte yok, yapay zeka açıklaması alınıyor...");
    setStr(t, StrId::MainWordMissingHint, "Çevrimdışı sözlükte yok — yapay zeka açıklaması için Enter'a basın.");
    setStr(t, StrId::MainAiCardLoadingTitle, "AI Bağlam ve Çeviri");
    setStr(t, StrId::MainAiAnalyzingFmt, "{0} ile analiz ediliyor...");
    setStr(t, StrId::MainAiWordHeader, "Bağlam ve Örnek");
    setStr(t, StrId::MainAiSentenceHeader, "Cümle Çevirisi");
    setStr(t, StrId::MainAiUnavailable, "AI Çevirisi Kullanılamıyor");
    setStr(t, StrId::MainSentencePressEnter, "Bu cümleyi çevirmek için Enter'a basın veya Çevir'e tıklayın.");
    setStr(t, StrId::MainNotePrefix, "Not · ");
    setStr(t, StrId::MainSetupBannerTitle, "Çevrimdışı sözlük ve yapay zeka modelini kurun");
    setStr(t, StrId::MainSetupBannerBody, "Anında sonuç için çevrimdışı sözlük, bağlamsal çeviri için yerel veya bulut AI modeli ekleyin.");
    setStr(t, StrId::MainOpenSetupBtn, "Kurulum Rehberi");

    setStr(t, StrId::SetWindowTitle, "HoverDict Ayarları");
    setStr(t, StrId::SetTabAiSetup, "AI Kurulumu");
    setStr(t, StrId::SetTabModelLibrary, "Model Kütüphanesi");
    setStr(t, StrId::SetTabGeneral, "Genel ve Diller");
    setStr(t, StrId::SetTabDictionaries, "Sözlükler");
    setStr(t, StrId::SetLocalStorage, "YEREL DEPOLAMA");
    setStr(t, StrId::SetModelSingular, "model");
    setStr(t, StrId::SetModelPlural, "model");
    setStr(t, StrId::SetHdrAiTitle, "AI Kurulumu ve Etkin Sağlayıcı");
    setStr(t, StrId::SetHdrAiSub, "Tek bir AI kaynağı, yerel model ve donanım hızlandırma seçin");
    setStr(t, StrId::SetHdrLibTitle, "Model Kütüphanesi ve İndirmeler");
    setStr(t, StrId::SetHdrLibSub, "GGUF modelleri indirin, disk kullanımını inceleyin ve gereksizleri silin");
    setStr(t, StrId::SetHdrGenTitle, "Genel, Görünüm ve Diller");
    setStr(t, StrId::SetHdrGenSub, "Kısayol, başlangıç, arayüz dili, kaynak diller, çeviri hedefi ve telaffuz");
    setStr(t, StrId::SetHdrDictTitle, "Çevrimdışı Sözlükler");
    setStr(t, StrId::SetHdrDictSub, "Anında <1ms yerel arama (.hdict, StarDict .ifo, MDict .mdx)");
    setStr(t, StrId::SetBtnAdvanced, "Gelişmiş Ayarlar...");
    setStr(t, StrId::SetBtnAddLocal, "+ Yerel Ekle...");
    setStr(t, StrId::SetBtnOpenFolder, "Klasörü Aç");
    setStr(t, StrId::SetBtnAddDict, "+ Sözlük Ekle");
    setStr(t, StrId::SetPendingFmt, "Bekleyen: {0}");

    setStr(t, StrId::SetSecAiProvider, "AI SAĞLAYICI (AYNI ANDA YALNIZCA BİRİ ETKİN)");
    setStr(t, StrId::SetProvBuiltinTitle, "Yerleşik Yerel (llama.cpp)");
    setStr(t, StrId::SetProvBuiltinSub, "Resmi HoverDict motoru · Model Kütüphanesi GGUF'larını çalıştırır");
    setStr(t, StrId::SetProvExternalTitle, "Harici Yerel (Ollama / LM Studio)");
    setStr(t, StrId::SetProvExternalSub, "Kendi yerel Ollama (11434) veya LM Studio sunucunuzu kullanın");
    setStr(t, StrId::SetProvCloudTitle, "Özel / Bulut API");
    setStr(t, StrId::SetProvCloudSub, "OpenAI, Gemini, DeepSeek veya özel API bağlantısı");
    setStr(t, StrId::SetProvOffTitle, "Yalnızca Çevrimdışı");
    setStr(t, StrId::SetProvOffSub, "Yalnızca anında çevrimdışı sözlükler · 0 AI yükü");
    setStr(t, StrId::SetSecBuiltinCfg, "YERLEŞİK YEREL (LLAMA.CPP) YAPILANDIRMASI");
    setStr(t, StrId::SetLblVisionModel, "Kelime ve Cümle Algılama (Vision)");
    setStr(t, StrId::SetLblTranslateModel, "Çeviri Modeli");
    setStr(t, StrId::SetNoVisionInstalled, "Vision modeli yüklü değil");
    setStr(t, StrId::SetDownloadFromLibHint, "Model Kütüphanesi'nden bir Vision modeli indirin");
    setStr(t, StrId::SetSameAsVision, "Vision Modeli ile Aynı (Hepsi Bir Arada)");
    setStr(t, StrId::SetSingleModelSub, "Tek model hem algılama hem çeviri yapar");
    setStr(t, StrId::SetLblHwAccel, "Donanım Hızlandırma");
    setStr(t, StrId::SetAccelCpuOnly, "Yalnızca CPU");
    setStr(t, StrId::SetBtnTestConn, "Bağlantıyı Test Et");
    setStr(t, StrId::SetBtnDownloadModels, "Modelleri İndir →");
    setStr(t, StrId::SetBtnAutoDetect, "Otomatik Algıla");
    setStr(t, StrId::SetSecLocalModelStorage, "YEREL MODEL DEPOLAMA");
    setStr(t, StrId::SetSubTabInstalledFmt, "Yüklü ({0})");
    setStr(t, StrId::SetSubTabOfficial, "Resmi Katalog");
    setStr(t, StrId::SetSubTabHuggingFace, "Hugging Face");
    setStr(t, StrId::SetFilterAll, "Tüm Modeller");
    setStr(t, StrId::SetFilterVision, "Vision (VLM)");
    setStr(t, StrId::SetFilterTranslators, "Çevirmenler");

    setStr(t, StrId::SetSecHoverTrigger, "ÜZERİNE GELME TETİKLEYİCİSİ");
    setStr(t, StrId::SetLblHoldShortcut, "Basılı Tutma Kısayolu");
    setStr(t, StrId::SetLblHoldDelay, "Bekleme Süresi");
    setStr(t, StrId::SetTogglePrefetchTitle, "Tuşa basıldığında ön arama");
    setStr(t, StrId::SetTogglePrefetchSub, "0ms gecikme için çoklu tuş basılıyken arka planda yakala");
    setStr(t, StrId::SetSecStartup, "BAŞLANGIÇ");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "Windows ile birlikte başlat");
    setStr(t, StrId::SetToggleLaunchStartupSub, "Windows oturumu açıldığında HoverDict'i otomatik başlat");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "Sistem tepsisinde küçültülmüş başlat");
    setStr(t, StrId::SetToggleStartMinimizedSub, "Açılışta ana pencereyi gizle ve arka planda sessizce çalış");
    setStr(t, StrId::SetSecAppearanceLang, "GÖRÜNÜM VE DİLLER");
    setStr(t, StrId::SetLblTheme, "Tema");
    setStr(t, StrId::SetLblUiLanguage, "Arayüz Dili");
    setStr(t, StrId::SetLblSourceLanguages, "Öncelikli Okuma Dilleri");
    setStr(t, StrId::SetSourceLangHint, "Hızlı kelime seçimi için ipucu; seçilmeyen diller yine de AI yedeğiyle çalışır.");
    setStr(t, StrId::SetLblTargetLanguage, "Çeviri Dili");
    setStr(t, StrId::SetToggleAutoDismiss, "İmleç ayrıldığında pencereyi gizle");
    setStr(t, StrId::SetSecPronunciation, "TELAFFUZ (TTS)");
    setStr(t, StrId::SetToggleAutoRead, "Üzerine gelince kelimeyi otomatik seslendir");
    setStr(t, StrId::SetLblVoiceAccent, "İngilizce Aksanı");
    setStr(t, StrId::SetAccentUs, "ABD İngilizcesi");
    setStr(t, StrId::SetAccentUk, "Birleşik Krallık");
    setStr(t, StrId::SetBtnRunSetupGuide, "Kurulum Rehberini Çalıştır...");

    setStr(t, StrId::SetSecDictPriority, "ÖNCELİK SIRASI (YUKARIDAN AŞAĞIYA)");
    setStr(t, StrId::SetNoDictsConfigured, "Yapılandırılmış sözlük yok");
    setStr(t, StrId::SetBtnMoveUp, "Yukarı Taşı");
    setStr(t, StrId::SetBtnMoveDown, "Aşağı Taşı");
    setStr(t, StrId::SetSecDictDownload, "ÇEVRİMDIŞI SÖZLÜK İNDİR");
    setStr(t, StrId::SetDictDownloadSub, "Açık kaynaklı sözlükler doğrudan dicts/ klasörüne kurulur");
    setStr(t, StrId::SetDictInstalledBadge, "Yüklü ✓");

    setStr(t, StrId::OnbWindowTitle, "HoverDict Hızlı Kurulum");
    setStr(t, StrId::OnbWelcomeTitle, "HoverDict'e Hoş Geldiniz");
    setStr(t, StrId::OnbStep1Name, "1. Diller");
    setStr(t, StrId::OnbStep2Name, "2. Sözlük");
    setStr(t, StrId::OnbStep3Name, "3. AI Modeli");
    setStr(t, StrId::OnbStep4Name, "4. Hazır");
    setStr(t, StrId::OnbStep1Title, "Dillerinizi Seçin");
    setStr(t, StrId::OnbStep1Sub, "Sık okuduğunuz kaynak dilleri ve çeviri hedef dilini seçin.");
    setStr(t, StrId::OnbStep1SourceLbl, "Okuduğunuz Diller (Çoklu Seçim)");
    setStr(t, StrId::OnbStep1SourceHint, "Hızlı kelime seçimine öncelik verir. Seçilmeyen diller (ör. Arapça) AI yedeğiyle otomatik çalışır.");
    setStr(t, StrId::OnbStep1TargetLbl, "Çeviri Dili");
    setStr(t, StrId::OnbStep1TargetHint, "Açıklamalar ve cümle çevirileri bu dilde gösterilir.");
    setStr(t, StrId::OnbStep2Title, "Çevrimdışı Sözlük İndirin");
    setStr(t, StrId::OnbStep2Sub, "Çevrimdışı sözlükler AI yanıtı gelmeden önce <1ms içinde anında tanım sunar.");
    setStr(t, StrId::OnbStep2InstalledTitle, "Yüklü Sözlükler");
    setStr(t, StrId::OnbStep2RecommendedTitle, "Önerilen İndirmeler");
    setStr(t, StrId::OnbStep2ImportBtn, "Yerel Sözlük İçe Aktar...");
    setStr(t, StrId::OnbStep2NoDictTip, "Bu adımı atlayıp yalnızca AI kullanabilir veya daha sonra Ayarlar'dan sözlük indirebilirsiniz.");
    setStr(t, StrId::OnbStep3Title, "AI Modelini Kurun");
    setStr(t, StrId::OnbStep3Sub, "AI; bağlamsal çeviri, karma diller, matematik/kod uyumu ve tüm diller için görsel yedek tanıma sağlar.");
    setStr(t, StrId::OnbStep3InstalledTitle, "Hazır Yerel Modeller");
    setStr(t, StrId::OnbStep3RecommendedTitle, "Önerilen Yerel Vision Modelleri");
    setStr(t, StrId::OnbStep3AltTitle, "Diğer Seçenekler");
    setStr(t, StrId::OnbStep3UseCloudOrOllama, "Ollama / Bulut API kullan (Ayarlar'da yapılandır)");
    setStr(t, StrId::OnbStep3UseOfflineOnly, "Yalnızca çevrimdışı sözlükler (AI'ı atla)");
    setStr(t, StrId::OnbStep4Title, "Kullanmaya Hazırsınız!");
    setStr(t, StrId::OnbStep4Sub, "HoverDict'i Windows'ta her yerde nasıl kullanacağınıza dair kısa rehber.");
    setStr(t, StrId::OnbTip1Title, "Herhangi Bir Kelimede Kısayolu Basılı Tutun");
    setStr(t, StrId::OnbTip1BodyFmt, "Tarayıcı, PDF, kod editörü veya oyunlarda bir kelimenin üzerinde {0} ({1} ms) basılı tutun.");
    setStr(t, StrId::OnbTip2Title, "Akıllı Çoklu Dil + Otomatik Yedekleme");
    setStr(t, StrId::OnbTip2Body, "Öncelikli diller anında yakalanır; diğer alfabeler otomatik olarak AI Vision ile tanınır.");
    setStr(t, StrId::OnbTip3Title, "İstediğiniz Zaman Özelleştirin");
    setStr(t, StrId::OnbTip3Body, "Sistem tepsisindeki HoverDict simgesine tıklayarak arama yapabilir, sözlük/model yönetebilir veya arayüz dilini değiştirebilirsiniz.");
    setStr(t, StrId::OnbBtnStart, "HoverDict'i Kullanmaya Başla");
    setStr(t, StrId::OnbStep2BrowseAllBtn, "Tüm Sözlüklere Göz At (Kaynak \xE2\x86\x92 Hedef)...");

    setStr(t, StrId::SetFooterDefaultTip, "Değişiklikler Kaydet ve Uygula'ya tıklayınca geçerli olur");
    setStr(t, StrId::SetFooterSaved, "Ayarlar kaydedildi ve uygulandı");
    setStr(t, StrId::SetFooterDownloadingFmt, "İndiriliyor: {0}  %{1}");
    setStr(t, StrId::SetFooterRemovingFmt, "Kaldırılıyor: {0}...");
    setStr(t, StrId::SetFooterDownloadedModelFmt, "{0} indirildi — AI Kurulumu'ndan seçebilirsiniz");
    setStr(t, StrId::SetFooterDownloadCancelled, "İndirme iptal edildi");
    setStr(t, StrId::SetFooterDownloadFailedFmt, "İndirme başarısız: {0}");
    setStr(t, StrId::SetFooterDeletedFreedFmt, "{0} silindi ({1} yer açıldı)");
    setStr(t, StrId::SetFooterRemovedFromLibFmt, "{0} kitaplıktan kaldırıldı");
    setStr(t, StrId::SetFooterDeleteFailedFmt, "Silme başarısız: {0}");
    setStr(t, StrId::SetFooterAddedManual, "Model kitaplığa eklendi — AI Kurulumu'ndan seçebilirsiniz");
    setStr(t, StrId::SetPipeOffline, "Yalnızca Çevrimdışı (0 VRAM / 0 ağ)");
    setStr(t, StrId::SetPipeNotConfigured, "Yapılandırılmadı");
    setStr(t, StrId::SetPipeNoModelSet, "Model seçilmedi");
    setStr(t, StrId::SetPipeNoModelInstalled, "Yüklü model yok");
    setStr(t, StrId::SetPipeNoVisionInstalled, "Yüklü Vision modeli yok");
    setStr(t, StrId::SetPipeSplitTag, "Ayrık");
    setStr(t, StrId::SetPipeBuiltinName, "Yerleşik llama.cpp");

    setStr(t, StrId::SetDropVisionTranslateTag, "Görsel + Çeviri");
    setStr(t, StrId::SetDropNoVlmTitle, "Henüz Vision (VLM) modeli yüklü değil");
    setStr(t, StrId::SetDropNoVlmSub, "Model Kitaplığı'ndan Qwen3.5 9B veya Qwen3-VL 4B indirin");
    setStr(t, StrId::SetDropSameAsVisionSub, "Tek model hem algılama hem çeviri yapar (en düşük VRAM)");
    setStr(t, StrId::SetDropDedicatedMtSplit, "Özel Çeviri Modeli (Ayrık)");
    setStr(t, StrId::SetDropTextLlmSplit, "Metin LLM Çevirmen (Ayrık)");
    setStr(t, StrId::SetDropVlmSplit, "Çevirmen Olarak VLM (Ayrık)");
    setStr(t, StrId::SetTagLocalVlm, "Yerel VLM");
    setStr(t, StrId::SetTagSplitTranslator, "Ayrık Çevirmen");
    setStr(t, StrId::SetHwProbing, "Donanım algılanıyor...");
    setStr(t, StrId::SetHwGpuNone, "GPU: Yok");
    setStr(t, StrId::SetHwNpuNone, "NPU: Algılanmadı");
    setStr(t, StrId::SetHwNeedsNpuRuntime, "NPU çalışma zamanı gerekir");
    setStr(t, StrId::SetHwModeCpuNote, "Saf CPU modu: --device none -ngl 0 --no-mmproj-offload (0 VRAM)");
    setStr(t, StrId::SetHwModeNpuMissing, "Mevcut çalışma zamanında NPU desteği yok; aşağıdan NPU seçin veya CPU'ya düşer");
    setStr(t, StrId::SetHwModeNpuNote, "Çıkarımı algılanan NPU cihazına (veya özel cihaza) aktarır");
    setStr(t, StrId::SetHwModeGpuOk, "En düşük gecikme için modeli ve görsel projektörü GPU'ya yükler");
    setStr(t, StrId::SetHwModeGpuMissing, "Mevcut llama-server GPU algılamadı (güvenli CPU yedeği)");
    setStr(t, StrId::SetHwModeAutoNote, "Otomatik mod varsa GPU'yu, yoksa NPU'yu, yoksa CPU'yu seçer");
    setStr(t, StrId::SetStatusScanningExt, "Ollama (11434) ve LM Studio (1234) taranıyor...");
    setStr(t, StrId::SetStatusDetectedFmt, "Algılandı: {0}");
    setStr(t, StrId::SetStatusNoExtFound, "Çalışan Ollama / LM Studio sunucusu bulunamadı");
    setStr(t, StrId::SetStatusTestingBuiltin, "Yerleşik llama-server test ediliyor...");
    setStr(t, StrId::SetStatusTestingExt, "Harici sunucu test ediliyor...");
    setStr(t, StrId::SetStatusTestingCloud, "API bağlantısı test ediliyor...");
    setStr(t, StrId::SetStatusTestingFmt, "Test ediliyor: {0}...");

    setStr(t, StrId::SetLibAcrossModelsFmt, "{0} yüklü model");
    setStr(t, StrId::SetLibFreeDiskFmt, "{0} boş alan");
    setStr(t, StrId::SetLibRoleVlm, "VLM");
    setStr(t, StrId::SetLibRoleTranslator, "Çevirmen");
    setStr(t, StrId::SetLibInUseActive, "Kullanımda (Aktif)");
    setStr(t, StrId::SetLibInUseVision, "Kullanımda (Görsel)");
    setStr(t, StrId::SetLibInUseTranslator, "Kullanımda (Çeviri)");
    setStr(t, StrId::SetLibInUseMt, "Kullanımda (MT)");
    setStr(t, StrId::SetLibVisionTag, "görsel");
    setStr(t, StrId::SetLibDiskUnit, "disk");
    setStr(t, StrId::SetLibQualShort, "Kalite");
    setStr(t, StrId::SetLibSpdShort, "Hız");
    setStr(t, StrId::SetLibOnDiskFmt, "Diskte \xC2\xB7 {0}");
    setStr(t, StrId::SetLibIncludeVisionFmt, "Görsel projektörü dahil et ({0} \xC2\xB7 {1})");
    setStr(t, StrId::SetMarketEnterRepoHint, "Depo kimliği (ör. unsloth/Qwen3.5-9B-GGUF) veya anahtar kelime girin");
    setStr(t, StrId::SetMarketSearching, "Hugging Face üzerinde GGUF modelleri aranıyor...");
    setStr(t, StrId::SetMarketFoundReposFmt, "{0} GGUF deposu bulundu — incelemek için birini seçin");
    setStr(t, StrId::SetMarketFetchingFilesFmt, "{0} için GGUF dosyaları alınıyor...");
    setStr(t, StrId::SetMarketFoundQuantsFmt, "{0} GGUF niceleme sürümü bulundu");

    setStr(t, StrId::ModelBadgeRecommended, "Önerilen");
    setStr(t, StrId::ModelBadgeBestTranslator, "En İyi Çeviri");
    setStr(t, StrId::ModelBadgeFastVision, "Hızlı Görsel");
    setStr(t, StrId::ModelBadgeUltraLightMt, "Ultra Hafif MT");
    setStr(t, StrId::ModelBadgeBalancedLight, "Dengeli Hafif");
    setStr(t, StrId::ModelBadgeDeepContext, "Derin Bağlam");
    setStr(t, StrId::ModelBadgeHighQuality, "Yüksek Kalite");
    setStr(t, StrId::ModelBadgeUltraLight, "Ultra Hafif");
    setStr(t, StrId::ModelBadgeFlagshipMoe, "Amiral MoE");
    setStr(t, StrId::ModelBadgeFlagshipMt, "Amiral MT");
    setStr(t, StrId::ModelDescQwen35_9B, "Hepsi bir arada şampiyon: akıcı çok dilli çeviri + keskin görsel OCR tek modelde.");
    setStr(t, StrId::ModelDescHyMt3_7B, "102 dilli üst düzey çeviri modeli, tam vurgu desteği; Qwen3-VL 4B ile harika eşleşir.");
    setStr(t, StrId::ModelDescQwen3Vl_4B, "Kanıtlanmış yüksek doğruluklu kelime/cümle algılayıcı; Hy-MT3 ile ideal görsel ön uç.");
    setStr(t, StrId::ModelDescHyMt3_1_8B, "Yalnızca 1.3 GB ile ticari çeviri API'lerini geçer! Düşük VRAM için zahmetsiz ayrık yükseltme.");
    setStr(t, StrId::ModelDescQwen35_4B, "~4 GB VRAM ile Qwen3-VL 4B'ye göre daha akıcı çeviri sunan yeni nesil yerel VLM.");
    setStr(t, StrId::ModelDescQwen3_14B, "Deyimler, argo ve zengin bağlam notları için 14B çok dilli genel model.");
    setStr(t, StrId::ModelDescGemma4_12B, "167 MB kompakt görsel kodlayıcı ile güçlü arayüz/el yazısı okuma ve doğal üslup.");
    setStr(t, StrId::ModelDescQwen35_2B, "4 GB dizüstüler veya ayrık modda hafif görsel algılama için en küçük yerel VLM.");
    setStr(t, StrId::ModelDescGemma4_26B, "4B aktif parametreli 26B MoE: RTX 3090/4090'da 4B hızıyla amiral düzeyinde kalite.");
    setStr(t, StrId::ModelDescHyMt3_30B, "30B MoE (3B aktif) amiral gemisi çeviri modeli ile anında stüdyo kalitesi.");

    setStr(t, StrId::CueAdvDevice, "Otomatik (ör. Vulkan0, CUDA0, HTP0)");
    setStr(t, StrId::CueAdvCpuThreads, "0 = Otomatik");
    setStr(t, StrId::CueAdvHfToken, "İsteğe bağlı (kısıtlı HF depoları için)");
    setStr(t, StrId::CueExtTransEp, "İsteğe bağlı (ana URL için boş bırakın)");
    setStr(t, StrId::CueExtTransModel, "İsteğe bağlı ayrık çeviri modeli");
    setStr(t, StrId::CueOptional, "İsteğe bağlı");
    setStr(t, StrId::CueMarketQuery, "ör. tencent/Hy-MT3-7B-GGUF veya unsloth/Qwen3.5-9B-GGUF");
    setStr(t, StrId::CueManualName, "Görünen ad (isteğe bağlı)");
    setStr(t, StrId::CueManualModelPath, ".gguf model dosyası yolu");
    setStr(t, StrId::CueManualMmprojPath, "Görsel için isteğe bağlı mmproj .gguf yolu");
    setStr(t, StrId::BrowseTitleLlamaExe, "llama-server.exe Seç");
    setStr(t, StrId::BrowseTitleDict, "Çevrimdışı Sözlük Ekle");
    setStr(t, StrId::BrowseTitleGguf, "Yerel GGUF Modeli Seç");
    setStr(t, StrId::BrowseTitleMmproj, "mmproj Görsel Dosyası Seç");

    setStr(t, StrId::DlgDictTitle, "Çevrimdışı Sözlük İndir");
    setStr(t, StrId::DlgDictSub, "Açık kaynaklı sözlükleri bulup indirmek için kaynak ve hedef dilleri seçin.");
    setStr(t, StrId::DlgDictSourceLang, "Kaynak Dil");
    setStr(t, StrId::DlgDictTargetLang, "Hedef Dil");
    setStr(t, StrId::DlgDictAllLanguages, "Tüm Diller");
    setStr(t, StrId::DlgDictSearchCue, "Ad veya dile göre filtrele...");
    setStr(t, StrId::DlgDictSwapTip, "Değiştir");
    setStr(t, StrId::DlgDictCatalogCountFmt, "{0} sözlük mevcut");
    setStr(t, StrId::DlgDictLoadingMore, "Tam FreeDict kataloğu yükleniyor...");
    setStr(t, StrId::DlgDictEmptyTitle, "Bu dil çifti için doğrudan çevrimdışı sözlük bulunamadı");
    setStr(t, StrId::DlgDictEmptyHint, "HoverDict AI tüm dil çiftlerini otomatik çevirir; İngilizce gibi ara sözlükler için Tümünü Göster'e tıklayın.");
    setStr(t, StrId::DlgDictShowAllBtn, "Tümünü Göster");
    setStr(t, StrId::DlgDictImportLocalBtn, "Yerel Dosya İçe Aktar...");
    setStr(t, StrId::SetBtnBrowseDicts, "Sözlük İndir...");
    setStr(t, StrId::SetDictBrowseCardSub, "Kaynak ve hedef dile göre 300+ açık kaynaklı sözlüğe göz atın (ECDICT, CC-CEDICT, FreeDict).");
    setStr(t, StrId::DictStageDownloading, "İndiriliyor...");
    setStr(t, StrId::DictStageExtracting, "Çıkarılıyor...");
    setStr(t, StrId::DictStageIndexing, "Dizin oluşturuluyor...");
    return t;
}

LangTable buildJa() {
    LangTable t = buildEn();
    setStr(t, StrId::Ok, "OK");
    setStr(t, StrId::Cancel, "キャンセル");
    setStr(t, StrId::SaveAndApply, "保存して適用");
    setStr(t, StrId::Apply, "適用");
    setStr(t, StrId::Close, "閉じる");
    setStr(t, StrId::Back, "戻る");
    setStr(t, StrId::Next, "次へ");
    setStr(t, StrId::Skip, "スキップ");
    setStr(t, StrId::SkipForNow, "今はスキップ");
    setStr(t, StrId::Done, "完了");
    setStr(t, StrId::Finish, "完了");
    setStr(t, StrId::Download, "ダウンロード");
    setStr(t, StrId::Downloading, "ダウンロード中...");
    setStr(t, StrId::Installed, "インストール済み");
    setStr(t, StrId::Delete, "削除");
    setStr(t, StrId::Remove, "削除");
    setStr(t, StrId::Browse, "参照...");
    setStr(t, StrId::Select, "選択");
    setStr(t, StrId::Copy, "コピー");
    setStr(t, StrId::Copied, "コピー済み");
    setStr(t, StrId::Lookup, "検索");
    setStr(t, StrId::Translate, "翻訳");
    setStr(t, StrId::Settings, "設定");
    setStr(t, StrId::SetupGuide, "初期設定ガイド");
    setStr(t, StrId::Auto, "自動");
    setStr(t, StrId::Dark, "ダーク");
    setStr(t, StrId::Light, "ライト");
    setStr(t, StrId::On, "オン");
    setStr(t, StrId::Off, "オフ");
    setStr(t, StrId::Active, "使用中");
    setStr(t, StrId::Unsaved, "未保存");
    setStr(t, StrId::InEffect, "適用中");
    setStr(t, StrId::TrayOpenMain, "HoverDict を開く");
    setStr(t, StrId::TrayEnabledFmt, "有効 ({0} を {1}ms 長押し)");
    setStr(t, StrId::TrayAutoRead, "ホバー時に自動読み上げ");
    setStr(t, StrId::TrayPreviewPopup, "ポップアップをプレビュー...");
    setStr(t, StrId::TrayImportDict, "辞書をインポート (.hdict / .ifo / .mdx)...");
    setStr(t, StrId::TraySetupGuide, "セットアップガイド...");
    setStr(t, StrId::TraySettings, "設定...");
    setStr(t, StrId::TrayOpenConfig, "config.json を開く");
    setStr(t, StrId::TrayQuit, "HoverDict を終了");
    setStr(t, StrId::TrayPausedTag, "[一時停止]");
    setStr(t, StrId::PopupNotFoundFetching, "オフライン辞書に見つかりません。AI文脈を取得中…");
    setStr(t, StrId::PopupNotFound, "オフライン辞書に見つかりません");
    setStr(t, StrId::PopupAiHeader, "文脈と文翻訳");
    setStr(t, StrId::PopupAiContextHeader, "文脈での意味");
    setStr(t, StrId::PopupFallbackLoading, "AIで単語と文脈を認識中…");
    setStr(t, StrId::PopupFallbackFailed, "単語を認識できませんでした（AI利用不可）");
    setStr(t, StrId::PopupFallbackTitle, "認識中…");
    setStr(t, StrId::MainSearchCue, "検索または翻訳する単語・文章を入力...");
    setStr(t, StrId::MainHoverPaused, "ホバー: 一時停止");
    setStr(t, StrId::MainHoverActiveFmt, "ホバー: {0} · {1}ms");
    setStr(t, StrId::MainStatusDictFmt, "オフライン辞書: {0} 語   ·   AI: {1}");
    setStr(t, StrId::MainStatusHoldFmt, "画面上の単語で {0}（{1} ms）を長押し、または上で入力して検索。");
    setStr(t, StrId::MainPreviewPopup, "プレビュー");
    setStr(t, StrId::MainSandboxHeaderFmt, "ここでホバー検索を試す  ·  {0} を長押し");
    setStr(t, StrId::MainQuickExamples, "クイック検索例");
    setStr(t, StrId::MainRecent, "最近の履歴");
    setStr(t, StrId::MainAiWordHeader, "文脈と例文");
    setStr(t, StrId::MainAiSentenceHeader, "文章翻訳");
    setStr(t, StrId::SetWindowTitle, "HoverDict 設定");
    setStr(t, StrId::SetTabAiSetup, "AI設定");
    setStr(t, StrId::SetTabModelLibrary, "モデル管理");
    setStr(t, StrId::SetTabGeneral, "一般と言語");
    setStr(t, StrId::SetTabDictionaries, "辞書");
    setStr(t, StrId::SetSecStartup, "起動設定");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "Windows 起動時に自動起動");
    setStr(t, StrId::SetToggleLaunchStartupSub, "Windows へのサインイン時に HoverDict を自動起動します");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "最小化してシステムトレイに起動");
    setStr(t, StrId::SetToggleStartMinimizedSub, "起動時にメインウィンドウを表示せずトレイで待機します");
    setStr(t, StrId::SetLblUiLanguage, "表示言語");
    setStr(t, StrId::SetLblSourceLanguages, "優先読取言語（複数選択）");
    setStr(t, StrId::SetLblTargetLanguage, "翻訳先言語");
    setStr(t, StrId::SetBtnRunSetupGuide, "セットアップガイドを開く...");
    setStr(t, StrId::SetFooterSaved, "設定を保存して適用しました");
    setStr(t, StrId::OnbWindowTitle, "HoverDict 初期セットアップ");
    setStr(t, StrId::OnbWelcomeTitle, "HoverDict へようこそ");
    setStr(t, StrId::OnbStep1Name, "1. 言語");
    setStr(t, StrId::OnbStep2Name, "2. 辞書");
    setStr(t, StrId::OnbStep3Name, "3. AIモデル");
    setStr(t, StrId::OnbStep4Name, "4. 完了");
    setStr(t, StrId::OnbStep1Title, "言語を選択");
    setStr(t, StrId::OnbStep1Sub, "よく読む言語（複数可）と翻訳先の言語を選んでください。");
    setStr(t, StrId::OnbStep1SourceLbl, "読む言語（複数選択）");
    setStr(t, StrId::OnbStep1SourceHint, "高速認識の優先ヒントです。未選択の言語もAIフォールバックで自動対応します。");
    setStr(t, StrId::OnbStep1TargetLbl, "翻訳先言語");
    setStr(t, StrId::OnbStep2Title, "オフライン辞書をダウンロード");
    setStr(t, StrId::OnbStep3Title, "AIモデルを設定");
    setStr(t, StrId::OnbStep4Title, "準備完了！");
    setStr(t, StrId::OnbBtnStart, "HoverDict を使い始める");
    return t;
}

LangTable buildKo() {
    LangTable t = buildEn();
    setStr(t, StrId::Ok, "확인");
    setStr(t, StrId::Cancel, "취소");
    setStr(t, StrId::SaveAndApply, "저장 및 적용");
    setStr(t, StrId::Apply, "적용");
    setStr(t, StrId::Close, "닫기");
    setStr(t, StrId::Back, "이전");
    setStr(t, StrId::Next, "다음");
    setStr(t, StrId::Skip, "건너뛰기");
    setStr(t, StrId::SkipForNow, "나중에 하기");
    setStr(t, StrId::Done, "완료");
    setStr(t, StrId::Finish, "마침");
    setStr(t, StrId::Download, "다운로드");
    setStr(t, StrId::Downloading, "다운로드 중...");
    setStr(t, StrId::Installed, "설치됨");
    setStr(t, StrId::Delete, "삭제");
    setStr(t, StrId::Remove, "제거");
    setStr(t, StrId::Browse, "찾아보기...");
    setStr(t, StrId::Copy, "복사");
    setStr(t, StrId::Copied, "복사됨");
    setStr(t, StrId::Lookup, "검색");
    setStr(t, StrId::Translate, "번역");
    setStr(t, StrId::Settings, "설정");
    setStr(t, StrId::SetupGuide, "설정 가이드");
    setStr(t, StrId::Auto, "자동");
    setStr(t, StrId::Dark, "다크");
    setStr(t, StrId::Light, "라이트");
    setStr(t, StrId::TrayOpenMain, "HoverDict 열기");
    setStr(t, StrId::TrayEnabledFmt, "사용 중 ({0} {1}ms 길게 누르기)");
    setStr(t, StrId::TrayAutoRead, "호버 시 자동 발음");
    setStr(t, StrId::TrayPreviewPopup, "팝업 카드 미리보기...");
    setStr(t, StrId::TrayImportDict, "사전 가져오기 (.hdict / .ifo / .mdx)...");
    setStr(t, StrId::TraySetupGuide, "초기 설정 가이드...");
    setStr(t, StrId::TraySettings, "설정...");
    setStr(t, StrId::TrayQuit, "HoverDict 종료");
    setStr(t, StrId::PopupNotFoundFetching, "오프라인 사전에 없음, AI 문맥 분석 중…");
    setStr(t, StrId::PopupNotFound, "오프라인 사전에 없음");
    setStr(t, StrId::PopupAiHeader, "문맥 및 문장 번역");
    setStr(t, StrId::PopupAiContextHeader, "문맥 의미");
    setStr(t, StrId::PopupFallbackLoading, "AI로 단어와 문맥 인식 중…");
    setStr(t, StrId::PopupFallbackFailed, "단어를 인식할 수 없습니다 (AI 사용 불가)");
    setStr(t, StrId::PopupFallbackTitle, "인식 중…");
    setStr(t, StrId::MainSearchCue, "검색하거나 번역할 단어 또는 문장을 입력하세요...");
    setStr(t, StrId::MainHoverPaused, "호버: 일시중지");
    setStr(t, StrId::MainHoverActiveFmt, "호버: {0} · {1}ms");
    setStr(t, StrId::MainStatusDictFmt, "오프라인 사전: {0} 항목   ·   AI: {1}");
    setStr(t, StrId::MainPreviewPopup, "팝업 미리보기");
    setStr(t, StrId::MainQuickExamples, "빠른 검색 예시");
    setStr(t, StrId::MainRecent, "최근 검색");
    setStr(t, StrId::SetWindowTitle, "HoverDict 설정");
    setStr(t, StrId::SetTabAiSetup, "AI 설정");
    setStr(t, StrId::SetTabModelLibrary, "모델 라이브러리");
    setStr(t, StrId::SetTabGeneral, "일반 및 언어");
    setStr(t, StrId::SetTabDictionaries, "사전");
    setStr(t, StrId::SetSecStartup, "시작 설정");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "Windows 시작 시 자동 실행");
    setStr(t, StrId::SetToggleLaunchStartupSub, "Windows에 로그인할 때 HoverDict를 자동으로 시작합니다");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "시스템 트레이로 최소화하여 시작");
    setStr(t, StrId::SetToggleStartMinimizedSub, "실행 시 메인 창을 숨기고 트레이에서 조용히 대기합니다");
    setStr(t, StrId::SetLblUiLanguage, "인터페이스 언어");
    setStr(t, StrId::SetLblSourceLanguages, "우선 인식 언어");
    setStr(t, StrId::SetLblTargetLanguage, "번역 언어");
    setStr(t, StrId::SetFooterSaved, "설정이 저장되고 적용되었습니다");
    setStr(t, StrId::OnbWindowTitle, "HoverDict 빠른 설정");
    setStr(t, StrId::OnbWelcomeTitle, "HoverDict에 오신 것을 환영합니다");
    setStr(t, StrId::OnbStep1Name, "1. 언어");
    setStr(t, StrId::OnbStep2Name, "2. 사전");
    setStr(t, StrId::OnbStep3Name, "3. AI 모델");
    setStr(t, StrId::OnbStep4Name, "4. 완료");
    setStr(t, StrId::OnbStep1Title, "언어 선택");
    setStr(t, StrId::OnbStep1SourceLbl, "읽는 언어 (다중 선택)");
    setStr(t, StrId::OnbStep1TargetLbl, "번역할 언어");
    setStr(t, StrId::OnbStep2Title, "오프라인 사전 다운로드");
    setStr(t, StrId::OnbStep3Title, "AI 모델 설정");
    setStr(t, StrId::OnbStep4Title, "준비 완료!");
    setStr(t, StrId::OnbBtnStart, "HoverDict 시작하기");
    return t;
}

LangTable buildEs() {
    LangTable t = buildEn();
    setStr(t, StrId::Cancel, "Cancelar");
    setStr(t, StrId::SaveAndApply, "Guardar y aplicar");
    setStr(t, StrId::Apply, "Aplicar");
    setStr(t, StrId::Close, "Cerrar");
    setStr(t, StrId::Back, "Atrás");
    setStr(t, StrId::Next, "Siguiente");
    setStr(t, StrId::Skip, "Omitir");
    setStr(t, StrId::SkipForNow, "Omitir por ahora");
    setStr(t, StrId::Done, "Listo");
    setStr(t, StrId::Download, "Descargar");
    setStr(t, StrId::Downloading, "Descargando...");
    setStr(t, StrId::Installed, "Instalado");
    setStr(t, StrId::Delete, "Eliminar");
    setStr(t, StrId::Remove, "Quitar");
    setStr(t, StrId::Browse, "Examinar...");
    setStr(t, StrId::Copy, "Copiar");
    setStr(t, StrId::Copied, "Copiado");
    setStr(t, StrId::Lookup, "Buscar");
    setStr(t, StrId::Translate, "Traducir");
    setStr(t, StrId::Settings, "Configuración");
    setStr(t, StrId::SetupGuide, "Guía inicial");
    setStr(t, StrId::Auto, "Auto");
    setStr(t, StrId::Dark, "Oscuro");
    setStr(t, StrId::Light, "Claro");
    setStr(t, StrId::TrayOpenMain, "Abrir HoverDict");
    setStr(t, StrId::TrayEnabledFmt, "Activo (Mantener {0} {1}ms)");
    setStr(t, StrId::TrayAutoRead, "Lectura automática al pasar");
    setStr(t, StrId::TrayPreviewPopup, "Vista previa...");
    setStr(t, StrId::TrayImportDict, "Importar diccionario (.hdict / .ifo / .mdx)...");
    setStr(t, StrId::TraySetupGuide, "Guía de configuración...");
    setStr(t, StrId::TraySettings, "Configuración...");
    setStr(t, StrId::TrayQuit, "Salir de HoverDict");
    setStr(t, StrId::PopupNotFoundFetching, "No está en el diccionario local, consultando IA...");
    setStr(t, StrId::PopupNotFound, "No encontrado en el diccionario local");
    setStr(t, StrId::PopupAiHeader, "Contexto y traducción");
    setStr(t, StrId::PopupAiContextHeader, "En contexto");
    setStr(t, StrId::PopupFallbackLoading, "Identificando palabra y contexto con IA...");
    setStr(t, StrId::PopupFallbackFailed, "No se pudo identificar la palabra (IA no disponible)");
    setStr(t, StrId::PopupFallbackTitle, "Reconociendo...");
    setStr(t, StrId::MainSearchCue, "Escribe una palabra o frase para buscar / traducir...");
    setStr(t, StrId::MainHoverPaused, "Hover: En pausa");
    setStr(t, StrId::MainPreviewPopup, "Vista previa");
    setStr(t, StrId::SetWindowTitle, "Configuración de HoverDict");
    setStr(t, StrId::SetTabAiSetup, "IA");
    setStr(t, StrId::SetTabModelLibrary, "Modelos");
    setStr(t, StrId::SetTabGeneral, "General e idiomas");
    setStr(t, StrId::SetTabDictionaries, "Diccionarios");
    setStr(t, StrId::SetSecStartup, "INICIO");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "Iniciar con Windows");
    setStr(t, StrId::SetToggleLaunchStartupSub, "Iniciar HoverDict automáticamente al iniciar sesión en Windows");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "Iniciar minimizado en la bandeja");
    setStr(t, StrId::SetToggleStartMinimizedSub, "Ocultar la ventana principal al iniciar y permanecer en la bandeja");
    setStr(t, StrId::SetLblUiLanguage, "Idioma de interfaz");
    setStr(t, StrId::SetLblSourceLanguages, "Idiomas de lectura prioritarios");
    setStr(t, StrId::SetLblTargetLanguage, "Traducir a");
    setStr(t, StrId::SetFooterSaved, "Configuración guardada y aplicada");
    setStr(t, StrId::OnbWindowTitle, "Configuración inicial de HoverDict");
    setStr(t, StrId::OnbWelcomeTitle, "Bienvenido a HoverDict");
    setStr(t, StrId::OnbStep1Name, "1. Idiomas");
    setStr(t, StrId::OnbStep2Name, "2. Diccionario");
    setStr(t, StrId::OnbStep3Name, "3. Modelo IA");
    setStr(t, StrId::OnbStep4Name, "4. Listo");
    setStr(t, StrId::OnbStep1Title, "Elige tus idiomas");
    setStr(t, StrId::OnbStep1SourceLbl, "Idiomas que lees (selección múltiple)");
    setStr(t, StrId::OnbStep1TargetLbl, "Traducir a");
    setStr(t, StrId::OnbStep2Title, "Descargar diccionario sin conexión");
    setStr(t, StrId::OnbStep3Title, "Configurar modelo de IA");
    setStr(t, StrId::OnbStep4Title, "¡Todo listo!");
    setStr(t, StrId::OnbBtnStart, "Comenzar a usar HoverDict");
    return t;
}

LangTable buildFr() {
    LangTable t = buildEn();
    setStr(t, StrId::Cancel, "Annuler");
    setStr(t, StrId::SaveAndApply, "Enregistrer");
    setStr(t, StrId::Apply, "Appliquer");
    setStr(t, StrId::Close, "Fermer");
    setStr(t, StrId::Back, "Retour");
    setStr(t, StrId::Next, "Suivant");
    setStr(t, StrId::Skip, "Ignorer");
    setStr(t, StrId::SkipForNow, "Plus tard");
    setStr(t, StrId::Download, "Télécharger");
    setStr(t, StrId::Downloading, "Téléchargement...");
    setStr(t, StrId::Installed, "Installé");
    setStr(t, StrId::Delete, "Supprimer");
    setStr(t, StrId::Remove, "Retirer");
    setStr(t, StrId::Browse, "Parcourir...");
    setStr(t, StrId::Copy, "Copier");
    setStr(t, StrId::Copied, "Copié");
    setStr(t, StrId::Lookup, "Chercher");
    setStr(t, StrId::Translate, "Traduire");
    setStr(t, StrId::Settings, "Paramètres");
    setStr(t, StrId::SetupGuide, "Guide initial");
    setStr(t, StrId::Dark, "Sombre");
    setStr(t, StrId::Light, "Clair");
    setStr(t, StrId::TrayOpenMain, "Ouvrir HoverDict");
    setStr(t, StrId::TrayEnabledFmt, "Actif (Maintenir {0} {1}ms)");
    setStr(t, StrId::TraySettings, "Paramètres...");
    setStr(t, StrId::TrayQuit, "Quitter HoverDict");
    setStr(t, StrId::PopupNotFoundFetching, "Absent du dictionnaire local, analyse IA en cours...");
    setStr(t, StrId::PopupNotFound, "Introuvable dans le dictionnaire local");
    setStr(t, StrId::PopupAiHeader, "Contexte et traduction");
    setStr(t, StrId::PopupAiContextHeader, "En contexte");
    setStr(t, StrId::PopupFallbackLoading, "Identification du mot par IA...");
    setStr(t, StrId::PopupFallbackFailed, "Impossible d'identifier le mot (IA indisponible)");
    setStr(t, StrId::PopupFallbackTitle, "Reconnaissance...");
    setStr(t, StrId::MainSearchCue, "Saisissez un mot ou une phrase à chercher / traduire...");
    setStr(t, StrId::SetWindowTitle, "Paramètres HoverDict");
    setStr(t, StrId::SetTabAiSetup, "IA");
    setStr(t, StrId::SetTabModelLibrary, "Modèles");
    setStr(t, StrId::SetTabGeneral, "Général et langues");
    setStr(t, StrId::SetTabDictionaries, "Dictionnaires");
    setStr(t, StrId::SetSecStartup, "DÉMARRAGE");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "Lancer au démarrage de Windows");
    setStr(t, StrId::SetToggleLaunchStartupSub, "Démarrer HoverDict automatiquement à l'ouverture de session");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "Démarrer réduit dans la barre d'état");
    setStr(t, StrId::SetToggleStartMinimizedSub, "Masquer la fenêtre principale au lancement et rester en arrière-plan");
    setStr(t, StrId::SetLblUiLanguage, "Langue de l'interface");
    setStr(t, StrId::SetLblSourceLanguages, "Langues de lecture prioritaires");
    setStr(t, StrId::SetLblTargetLanguage, "Traduire vers");
    setStr(t, StrId::SetFooterSaved, "Paramètres enregistrés et appliqués");
    setStr(t, StrId::OnbWindowTitle, "Configuration HoverDict");
    setStr(t, StrId::OnbWelcomeTitle, "Bienvenue dans HoverDict");
    setStr(t, StrId::OnbStep1Name, "1. Langues");
    setStr(t, StrId::OnbStep2Name, "2. Dictionnaire");
    setStr(t, StrId::OnbStep3Name, "3. Modèle IA");
    setStr(t, StrId::OnbStep4Name, "4. Prêt");
    setStr(t, StrId::OnbStep1Title, "Choisissez vos langues");
    setStr(t, StrId::OnbStep1SourceLbl, "Langues lues (sélection multiple)");
    setStr(t, StrId::OnbStep1TargetLbl, "Traduire vers");
    setStr(t, StrId::OnbStep2Title, "Télécharger un dictionnaire hors ligne");
    setStr(t, StrId::OnbStep3Title, "Configurer le modèle IA");
    setStr(t, StrId::OnbStep4Title, "Vous êtes prêt !");
    setStr(t, StrId::OnbBtnStart, "Commencer avec HoverDict");
    return t;
}

LangTable buildDe() {
    LangTable t = buildEn();
    setStr(t, StrId::Cancel, "Abbrechen");
    setStr(t, StrId::SaveAndApply, "Speichern");
    setStr(t, StrId::Apply, "Anwenden");
    setStr(t, StrId::Close, "Schließen");
    setStr(t, StrId::Back, "Zurück");
    setStr(t, StrId::Next, "Weiter");
    setStr(t, StrId::Skip, "Überspringen");
    setStr(t, StrId::SkipForNow, "Später");
    setStr(t, StrId::Download, "Herunterladen");
    setStr(t, StrId::Downloading, "Wird geladen...");
    setStr(t, StrId::Installed, "Installiert");
    setStr(t, StrId::Delete, "Löschen");
    setStr(t, StrId::Remove, "Entfernen");
    setStr(t, StrId::Browse, "Durchsuchen...");
    setStr(t, StrId::Copy, "Kopieren");
    setStr(t, StrId::Copied, "Kopiert");
    setStr(t, StrId::Lookup, "Nachschlagen");
    setStr(t, StrId::Translate, "Übersetzen");
    setStr(t, StrId::Settings, "Einstellungen");
    setStr(t, StrId::SetupGuide, "Einrichtung");
    setStr(t, StrId::Dark, "Dunkel");
    setStr(t, StrId::Light, "Hell");
    setStr(t, StrId::TrayOpenMain, "HoverDict öffnen");
    setStr(t, StrId::TraySettings, "Einstellungen...");
    setStr(t, StrId::TrayQuit, "HoverDict beenden");
    setStr(t, StrId::PopupNotFoundFetching, "Nicht im Offline-Wörterbuch, KI-Kontext wird geladen...");
    setStr(t, StrId::PopupNotFound, "Nicht im Offline-Wörterbuch gefunden");
    setStr(t, StrId::PopupAiHeader, "Kontext & Übersetzung");
    setStr(t, StrId::PopupAiContextHeader, "Im Kontext");
    setStr(t, StrId::PopupFallbackLoading, "Wort wird mit KI erkannt...");
    setStr(t, StrId::PopupFallbackFailed, "Wort konnte nicht erkannt werden (KI nicht verfügbar)");
    setStr(t, StrId::PopupFallbackTitle, "Erkennung...");
    setStr(t, StrId::MainSearchCue, "Wort oder Satz zum Nachschlagen / Übersetzen eingeben...");
    setStr(t, StrId::SetWindowTitle, "HoverDict Einstellungen");
    setStr(t, StrId::SetTabAiSetup, "KI-Einrichtung");
    setStr(t, StrId::SetTabModelLibrary, "Modelle");
    setStr(t, StrId::SetTabGeneral, "Allgemein & Sprachen");
    setStr(t, StrId::SetTabDictionaries, "Wörterbücher");
    setStr(t, StrId::SetSecStartup, "AUTOSTART");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "Mit Windows starten");
    setStr(t, StrId::SetToggleLaunchStartupSub, "HoverDict automatisch bei der Windows-Anmeldung starten");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "Minimiert im Infobereich starten");
    setStr(t, StrId::SetToggleStartMinimizedSub, "Hauptfenster beim Start ausblenden und im Hintergrund ausführen");
    setStr(t, StrId::SetLblUiLanguage, "Oberflächensprache");
    setStr(t, StrId::SetLblSourceLanguages, "Bevorzugte Lesesprachen");
    setStr(t, StrId::SetLblTargetLanguage, "Übersetzen nach");
    setStr(t, StrId::SetFooterSaved, "Einstellungen gespeichert und angewendet");
    setStr(t, StrId::OnbWindowTitle, "HoverDict Einrichtung");
    setStr(t, StrId::OnbWelcomeTitle, "Willkommen bei HoverDict");
    setStr(t, StrId::OnbStep1Name, "1. Sprachen");
    setStr(t, StrId::OnbStep2Name, "2. Wörterbuch");
    setStr(t, StrId::OnbStep3Name, "3. KI-Modell");
    setStr(t, StrId::OnbStep4Name, "4. Fertig");
    setStr(t, StrId::OnbStep1Title, "Sprachen auswählen");
    setStr(t, StrId::OnbStep1SourceLbl, "Lesesprachen (Mehrfachauswahl)");
    setStr(t, StrId::OnbStep1TargetLbl, "Übersetzen nach");
    setStr(t, StrId::OnbStep2Title, "Offline-Wörterbuch herunterladen");
    setStr(t, StrId::OnbStep3Title, "KI-Modell einrichten");
    setStr(t, StrId::OnbStep4Title, "Startklar!");
    setStr(t, StrId::OnbBtnStart, "HoverDict starten");
    return t;
}

LangTable buildRu() {
    LangTable t = buildEn();
    setStr(t, StrId::Cancel, "Отмена");
    setStr(t, StrId::SaveAndApply, "Сохранить");
    setStr(t, StrId::Apply, "Применить");
    setStr(t, StrId::Close, "Закрыть");
    setStr(t, StrId::Back, "Назад");
    setStr(t, StrId::Next, "Далее");
    setStr(t, StrId::Skip, "Пропустить");
    setStr(t, StrId::SkipForNow, "Позже");
    setStr(t, StrId::Download, "Скачать");
    setStr(t, StrId::Downloading, "Загрузка...");
    setStr(t, StrId::Installed, "Установлено");
    setStr(t, StrId::Delete, "Удалить");
    setStr(t, StrId::Remove, "Убрать");
    setStr(t, StrId::Browse, "Обзор...");
    setStr(t, StrId::Copy, "Копировать");
    setStr(t, StrId::Copied, "Скопировано");
    setStr(t, StrId::Lookup, "Найти");
    setStr(t, StrId::Translate, "Перевести");
    setStr(t, StrId::Settings, "Настройки");
    setStr(t, StrId::SetupGuide, "Мастер настройки");
    setStr(t, StrId::Auto, "Авто");
    setStr(t, StrId::Dark, "Тёмная");
    setStr(t, StrId::Light, "Светлая");
    setStr(t, StrId::TrayOpenMain, "Открыть HoverDict");
    setStr(t, StrId::TraySettings, "Настройки...");
    setStr(t, StrId::TrayQuit, "Выйти из HoverDict");
    setStr(t, StrId::PopupNotFoundFetching, "Нет в офлайн-словаре, запрос к ИИ...");
    setStr(t, StrId::PopupNotFound, "Не найдено в офлайн-словаре");
    setStr(t, StrId::PopupAiHeader, "Контекст и перевод");
    setStr(t, StrId::PopupAiContextHeader, "В контексте");
    setStr(t, StrId::PopupFallbackLoading, "Распознавание слова с помощью ИИ...");
    setStr(t, StrId::PopupFallbackFailed, "Не удалось распознать слово (ИИ недоступен)");
    setStr(t, StrId::PopupFallbackTitle, "Распознавание...");
    setStr(t, StrId::MainSearchCue, "Введите слово или фразу для поиска / перевода...");
    setStr(t, StrId::SetWindowTitle, "Настройки HoverDict");
    setStr(t, StrId::SetTabAiSetup, "Настройка ИИ");
    setStr(t, StrId::SetTabModelLibrary, "Модели");
    setStr(t, StrId::SetTabGeneral, "Общие и языки");
    setStr(t, StrId::SetTabDictionaries, "Словари");
    setStr(t, StrId::SetSecStartup, "АВТОЗАПУСК");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "Запускать вместе с Windows");
    setStr(t, StrId::SetToggleLaunchStartupSub, "Автоматически запускать HoverDict при входе в Windows");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "Запускать свёрнутым в трей");
    setStr(t, StrId::SetToggleStartMinimizedSub, "Скрывать главное окно при запуске и работать в фоновом режиме");
    setStr(t, StrId::SetLblUiLanguage, "Язык интерфейса");
    setStr(t, StrId::SetLblSourceLanguages, "Приоритетные языки чтения");
    setStr(t, StrId::SetLblTargetLanguage, "Переводить на");
    setStr(t, StrId::SetFooterSaved, "Настройки сохранены и применены");
    setStr(t, StrId::OnbWindowTitle, "Настройка HoverDict");
    setStr(t, StrId::OnbWelcomeTitle, "Добро пожаловать в HoverDict");
    setStr(t, StrId::OnbStep1Name, "1. Языки");
    setStr(t, StrId::OnbStep2Name, "2. Словарь");
    setStr(t, StrId::OnbStep3Name, "3. Модель ИИ");
    setStr(t, StrId::OnbStep4Name, "4. Готово");
    setStr(t, StrId::OnbStep1Title, "Выберите языки");
    setStr(t, StrId::OnbStep1SourceLbl, "Языки чтения (несколько)");
    setStr(t, StrId::OnbStep1TargetLbl, "Переводить на");
    setStr(t, StrId::OnbStep2Title, "Скачать офлайн-словарь");
    setStr(t, StrId::OnbStep3Title, "Настроить модель ИИ");
    setStr(t, StrId::OnbStep4Title, "Всё готово!");
    setStr(t, StrId::OnbBtnStart, "Начать работу");
    return t;
}

LangTable buildAr() {
    LangTable t = buildEn();
    setStr(t, StrId::Ok, "موافق");
    setStr(t, StrId::Cancel, "إلغاء");
    setStr(t, StrId::SaveAndApply, "حفظ وتطبيق");
    setStr(t, StrId::Apply, "تطبيق");
    setStr(t, StrId::Close, "إغلاق");
    setStr(t, StrId::Back, "السابق");
    setStr(t, StrId::Next, "التالي");
    setStr(t, StrId::Skip, "تخطي");
    setStr(t, StrId::SkipForNow, "تخطي الآن");
    setStr(t, StrId::Download, "تنزيل");
    setStr(t, StrId::Downloading, "جارٍ التنزيل...");
    setStr(t, StrId::Installed, "مثبّت");
    setStr(t, StrId::Delete, "حذف");
    setStr(t, StrId::Copy, "نسخ");
    setStr(t, StrId::Copied, "تم النسخ");
    setStr(t, StrId::Lookup, "بحث");
    setStr(t, StrId::Translate, "ترجمة");
    setStr(t, StrId::Settings, "الإعدادات");
    setStr(t, StrId::SetupGuide, "دليل الإعداد");
    setStr(t, StrId::Auto, "تلقائي");
    setStr(t, StrId::Dark, "داكن");
    setStr(t, StrId::Light, "فاتح");
    setStr(t, StrId::TrayOpenMain, "فتح HoverDict");
    setStr(t, StrId::TraySettings, "الإعدادات...");
    setStr(t, StrId::TrayQuit, "إنهاء HoverDict");
    setStr(t, StrId::PopupNotFoundFetching, "غير موجود في القاموس المحلي، جارٍ الجلب عبر الذكاء الاصطناعي...");
    setStr(t, StrId::PopupNotFound, "غير موجود في القاموس المحلي");
    setStr(t, StrId::PopupAiHeader, "السياق والترجمة");
    setStr(t, StrId::PopupAiContextHeader, "في السياق");
    setStr(t, StrId::PopupFallbackLoading, "جارٍ التعرّف على الكلمة بالذكاء الاصطناعي...");
    setStr(t, StrId::PopupFallbackFailed, "تعذّر التعرّف على الكلمة");
    setStr(t, StrId::PopupFallbackTitle, "جارٍ التعرّف...");
    setStr(t, StrId::MainSearchCue, "اكتب كلمة أو جملة للبحث أو الترجمة...");
    setStr(t, StrId::SetWindowTitle, "إعدادات HoverDict");
    setStr(t, StrId::SetTabAiSetup, "إعداد الذكاء");
    setStr(t, StrId::SetTabModelLibrary, "النماذج");
    setStr(t, StrId::SetTabGeneral, "عام واللغات");
    setStr(t, StrId::SetTabDictionaries, "القواميس");
    setStr(t, StrId::SetSecStartup, "بدء التشغيل");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "التشغيل عند بدء Windows");
    setStr(t, StrId::SetToggleLaunchStartupSub, "تشغيل HoverDict تلقائيًا عند تسجيل الدخول إلى Windows");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "البدء مصغرًا في علبة النظام");
    setStr(t, StrId::SetToggleStartMinimizedSub, "إخفاء النافذة الرئيسية عند التشغيل والعمل بهدوء في الخلفية");
    setStr(t, StrId::SetLblUiLanguage, "لغة الواجهة");
    setStr(t, StrId::SetLblSourceLanguages, "لغات القراءة ذات الأولوية");
    setStr(t, StrId::SetLblTargetLanguage, "الترجمة إلى");
    setStr(t, StrId::SetFooterSaved, "تم حفظ الإعدادات وتطبيقها");
    setStr(t, StrId::OnbWindowTitle, "إعداد HoverDict السريع");
    setStr(t, StrId::OnbWelcomeTitle, "مرحبًا بك في HoverDict");
    setStr(t, StrId::OnbStep1Name, "1. اللغات");
    setStr(t, StrId::OnbStep2Name, "2. القاموس");
    setStr(t, StrId::OnbStep3Name, "3. نموذج AI");
    setStr(t, StrId::OnbStep4Name, "4. جاهز");
    setStr(t, StrId::OnbStep1Title, "اختر لغاتك");
    setStr(t, StrId::OnbStep1SourceLbl, "لغات القراءة (اختيار متعدد)");
    setStr(t, StrId::OnbStep1TargetLbl, "الترجمة إلى");
    setStr(t, StrId::OnbStep2Title, "تنزيل قاموس دون اتصال");
    setStr(t, StrId::OnbStep3Title, "إعداد نموذج الذكاء الاصطناعي");
    setStr(t, StrId::OnbStep4Title, "أنت جاهز الآن!");
    setStr(t, StrId::OnbBtnStart, "ابدأ استخدام HoverDict");
    return t;
}

LangTable buildPt() {
    LangTable t = buildEn();
    setStr(t, StrId::Cancel, "Cancelar");
    setStr(t, StrId::SaveAndApply, "Salvar e aplicar");
    setStr(t, StrId::Apply, "Aplicar");
    setStr(t, StrId::Close, "Fechar");
    setStr(t, StrId::Back, "Voltar");
    setStr(t, StrId::Next, "Avançar");
    setStr(t, StrId::Skip, "Pular");
    setStr(t, StrId::SkipForNow, "Pular por agora");
    setStr(t, StrId::Download, "Baixar");
    setStr(t, StrId::Downloading, "Baixando...");
    setStr(t, StrId::Installed, "Instalado");
    setStr(t, StrId::Delete, "Excluir");
    setStr(t, StrId::Copy, "Copiar");
    setStr(t, StrId::Copied, "Copiado");
    setStr(t, StrId::Lookup, "Consultar");
    setStr(t, StrId::Translate, "Traduzir");
    setStr(t, StrId::Settings, "Configurações");
    setStr(t, StrId::SetupGuide, "Guia inicial");
    setStr(t, StrId::Dark, "Escuro");
    setStr(t, StrId::Light, "Claro");
    setStr(t, StrId::TrayOpenMain, "Abrir HoverDict");
    setStr(t, StrId::TraySettings, "Configurações...");
    setStr(t, StrId::TrayQuit, "Sair do HoverDict");
    setStr(t, StrId::PopupNotFoundFetching, "Fora do dicionário local, consultando IA...");
    setStr(t, StrId::PopupNotFound, "Não encontrado no dicionário local");
    setStr(t, StrId::PopupAiHeader, "Contexto e tradução");
    setStr(t, StrId::PopupAiContextHeader, "No contexto");
    setStr(t, StrId::PopupFallbackLoading, "Identificando palavra com IA...");
    setStr(t, StrId::PopupFallbackTitle, "Reconhecendo...");
    setStr(t, StrId::SetWindowTitle, "Configurações do HoverDict");
    setStr(t, StrId::SetTabAiSetup, "IA");
    setStr(t, StrId::SetTabModelLibrary, "Modelos");
    setStr(t, StrId::SetTabGeneral, "Geral e idiomas");
    setStr(t, StrId::SetTabDictionaries, "Dicionários");
    setStr(t, StrId::SetSecStartup, "INICIALIZAÇÃO");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "Iniciar com o Windows");
    setStr(t, StrId::SetToggleLaunchStartupSub, "Iniciar o HoverDict automaticamente ao entrar no Windows");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "Iniciar minimizado na bandeja");
    setStr(t, StrId::SetToggleStartMinimizedSub, "Ocultar a janela principal ao iniciar e rodar em segundo plano");
    setStr(t, StrId::SetLblUiLanguage, "Idioma da interface");
    setStr(t, StrId::SetLblSourceLanguages, "Idiomas de leitura prioritários");
    setStr(t, StrId::SetLblTargetLanguage, "Traduzir para");
    setStr(t, StrId::SetFooterSaved, "Configurações salvas e aplicadas");
    setStr(t, StrId::OnbWindowTitle, "Configuração do HoverDict");
    setStr(t, StrId::OnbWelcomeTitle, "Bem-vindo ao HoverDict");
    setStr(t, StrId::OnbStep1Name, "1. Idiomas");
    setStr(t, StrId::OnbStep2Name, "2. Dicionário");
    setStr(t, StrId::OnbStep3Name, "3. Modelo IA");
    setStr(t, StrId::OnbStep4Name, "4. Pronto");
    setStr(t, StrId::OnbBtnStart, "Começar a usar");
    return t;
}

LangTable buildIt() {
    LangTable t = buildEn();
    setStr(t, StrId::Cancel, "Annulla");
    setStr(t, StrId::SaveAndApply, "Salva e applica");
    setStr(t, StrId::Apply, "Applica");
    setStr(t, StrId::Close, "Chiudi");
    setStr(t, StrId::Back, "Indietro");
    setStr(t, StrId::Next, "Avanti");
    setStr(t, StrId::Skip, "Salta");
    setStr(t, StrId::SkipForNow, "Salta per ora");
    setStr(t, StrId::Download, "Scarica");
    setStr(t, StrId::Downloading, "Download...");
    setStr(t, StrId::Installed, "Installato");
    setStr(t, StrId::Delete, "Elimina");
    setStr(t, StrId::Copy, "Copia");
    setStr(t, StrId::Copied, "Copiato");
    setStr(t, StrId::Lookup, "Cerca");
    setStr(t, StrId::Translate, "Traduci");
    setStr(t, StrId::Settings, "Impostazioni");
    setStr(t, StrId::SetupGuide, "Guida iniziale");
    setStr(t, StrId::Dark, "Scuro");
    setStr(t, StrId::Light, "Chiaro");
    setStr(t, StrId::TrayOpenMain, "Apri HoverDict");
    setStr(t, StrId::TraySettings, "Impostazioni...");
    setStr(t, StrId::TrayQuit, "Esci da HoverDict");
    setStr(t, StrId::PopupNotFoundFetching, "Non nel dizionario offline, analisi IA in corso...");
    setStr(t, StrId::PopupNotFound, "Non trovato nel dizionario offline");
    setStr(t, StrId::PopupAiHeader, "Contesto e traduzione");
    setStr(t, StrId::PopupAiContextHeader, "Nel contesto");
    setStr(t, StrId::PopupFallbackLoading, "Riconoscimento parola con IA...");
    setStr(t, StrId::PopupFallbackTitle, "Riconoscimento...");
    setStr(t, StrId::SetWindowTitle, "Impostazioni HoverDict");
    setStr(t, StrId::SetTabAiSetup, "IA");
    setStr(t, StrId::SetTabModelLibrary, "Modelli");
    setStr(t, StrId::SetTabGeneral, "Generale e lingue");
    setStr(t, StrId::SetTabDictionaries, "Dizionari");
    setStr(t, StrId::SetSecStartup, "AVVIO");
    setStr(t, StrId::SetToggleLaunchStartupTitle, "Avvia con Windows");
    setStr(t, StrId::SetToggleLaunchStartupSub, "Avvia HoverDict automaticamente all'accesso a Windows");
    setStr(t, StrId::SetToggleStartMinimizedTitle, "Avvia ridotto a icona nella tray");
    setStr(t, StrId::SetToggleStartMinimizedSub, "Nascondi la finestra principale all'avvio ed esegui in background");
    setStr(t, StrId::SetLblUiLanguage, "Lingua interfaccia");
    setStr(t, StrId::SetLblSourceLanguages, "Lingue di lettura prioritarie");
    setStr(t, StrId::SetLblTargetLanguage, "Traduci in");
    setStr(t, StrId::SetFooterSaved, "Impostazioni salvate e applicate");
    setStr(t, StrId::OnbWindowTitle, "Configurazione HoverDict");
    setStr(t, StrId::OnbWelcomeTitle, "Benvenuto in HoverDict");
    setStr(t, StrId::OnbStep1Name, "1. Lingue");
    setStr(t, StrId::OnbStep2Name, "2. Dizionario");
    setStr(t, StrId::OnbStep3Name, "3. Modello IA");
    setStr(t, StrId::OnbStep4Name, "4. Pronto");
    setStr(t, StrId::OnbBtnStart, "Inizia a usare HoverDict");
    return t;
}

const std::array<LangTable, kUiLangCount>& allTables() {
    static const std::array<LangTable, kUiLangCount> kTables = {{
        buildEn(),
        buildZhHans(),
        buildZhHant(),
        buildTr(),
        buildJa(),
        buildKo(),
        buildEs(),
        buildFr(),
        buildDe(),
        buildRu(),
        buildAr(),
        buildPt(),
        buildIt(),
    }};
    return kTables;
}

} // namespace

const std::vector<UiLangPreset>& uiLanguagePresets() {
    static const std::vector<UiLangPreset> kList = {
        { "auto",    L"System Default (Auto)" },
        { "en",      L"English" },
        { "zh-Hans", L"\x7B80\x4F53\x4E2D\x6587 (Simplified Chinese)" },
        { "zh-Hant", L"\x7E41\x9AD4\x4E2D\x6587 (Traditional Chinese)" },
        { "tr",      L"T\x00FCrk\x00E7" L"e (Turkish)" },
        { "ja",      L"\x65E5\x672C\x8A9E (Japanese)" },
        { "ko",      L"\xD55C\xAD6D\xC5B4 (Korean)" },
        { "es",      L"Espa\x00F1ol (Spanish)" },
        { "fr",      L"Fran\x00E7" L"ais (French)" },
        { "de",      L"Deutsch (German)" },
        { "ru",      L"\x0420\x0443\x0441\x0441\x043A\x0438\x0439 (Russian)" },
        { "ar",      L"\x0627\x0644\x0639\x0631\x0628\x064A\x0629 (Arabic)" },
        { "pt",      L"Portugu\x00EAs (Portuguese)" },
        { "it",      L"Italiano (Italian)" },
    };
    return kList;
}

const std::vector<SourceLangPreset>& sourceLanguagePresets() {
    static const std::vector<SourceLangPreset> kList = {
        { "en", "English",    L"English",                        "en" },
        { "zh", "Chinese",    L"\x4E2D\x6587 (Chinese)",         "zh" },
        { "tr", "Turkish",    L"T\x00FCrk\x00E7" L"e (Turkish)", "tr" },
        { "ja", "Japanese",   L"\x65E5\x672C\x8A9E (Japanese)",  "ja" },
        { "ko", "Korean",     L"\xD55C\xAD6D\xC5B4 (Korean)",    "ko" },
        { "es", "Spanish",    L"Espa\x00F1ol",                   "es" },
        { "fr", "French",     L"Fran\x00E7" L"ais",              "fr" },
        { "de", "German",     L"Deutsch",                        "de" },
        { "ru", "Russian",    L"\x0420\x0443\x0441\x0441\x043A\x0438\x0439", "ru" },
        { "ar", "Arabic",     L"\x0627\x0644\x0639\x0631\x0628\x064A\x0629", "ar" },
        { "pt", "Portuguese", L"Portugu\x00EAs",                 "pt" },
        { "it", "Italian",    L"Italiano",                       "it" },
    };
    return kList;
}

const std::vector<TargetLangPreset>& targetLanguagePresets() {
    static const std::vector<TargetLangPreset> kList = {
        { "Simplified Chinese",  L"Simplified Chinese (\x7B80\x4F53\x4E2D\x6587)" },
        { "Traditional Chinese", L"Traditional Chinese (\x7E41\x9AD4\x4E2D\x6587)" },
        { "English",             L"English" },
        { "Turkish",             L"Turkish (T\x00FCrk\x00E7" L"e)" },
        { "Japanese",            L"Japanese (\x65E5\x672C\x8A9E)" },
        { "Korean",              L"Korean (\xD55C\xAD6D\xC5B4)" },
        { "Spanish",             L"Spanish (Espa\x00F1ol)" },
        { "French",              L"French (Fran\x00E7" L"ais)" },
        { "German",              L"German (Deutsch)" },
        { "Russian",             L"Russian (\x0420\x0443\x0441\x0441\x043A\x0438\x0439)" },
        { "Arabic",              L"Arabic (\x0627\x0644\x0639\x0631\x0628\x064A\x0629)" },
        { "Portuguese",          L"Portuguese (Portugu\x00EAs)" },
        { "Italian",             L"Italian (Italiano)" },
    };
    return kList;
}

UiLang parseUiLanguageCode(const std::string& raw) {
    std::string s = toLowerAscii(trimAscii(raw));
    for (char& c : s) if (c == '_') c = '-';
    if (s.rfind("zh-hant", 0) == 0 || s == "zh-tw" || s == "zh-hk" || s == "zh-mo") return UiLang::ZhHant;
    if (s.rfind("zh", 0) == 0) return UiLang::ZhHans;
    if (s.rfind("tr", 0) == 0) return UiLang::Tr;
    if (s.rfind("ja", 0) == 0) return UiLang::Ja;
    if (s.rfind("ko", 0) == 0) return UiLang::Ko;
    if (s.rfind("es", 0) == 0) return UiLang::Es;
    if (s.rfind("fr", 0) == 0) return UiLang::Fr;
    if (s.rfind("de", 0) == 0) return UiLang::De;
    if (s.rfind("ru", 0) == 0) return UiLang::Ru;
    if (s.rfind("ar", 0) == 0) return UiLang::Ar;
    if (s.rfind("pt", 0) == 0) return UiLang::Pt;
    if (s.rfind("it", 0) == 0) return UiLang::It;
    return UiLang::En;
}

std::string uiLanguageToCode(UiLang lang) {
    switch (lang) {
        case UiLang::En:     return "en";
        case UiLang::ZhHans: return "zh-Hans";
        case UiLang::ZhHant: return "zh-Hant";
        case UiLang::Tr:     return "tr";
        case UiLang::Ja:     return "ja";
        case UiLang::Ko:     return "ko";
        case UiLang::Es:     return "es";
        case UiLang::Fr:     return "fr";
        case UiLang::De:     return "de";
        case UiLang::Ru:     return "ru";
        case UiLang::Ar:     return "ar";
        case UiLang::Pt:     return "pt";
        case UiLang::It:     return "it";
        default:             return "en";
    }
}

UiLang detectSystemUiLanguage() {
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    LANGID langId = GetUserDefaultUILanguage();
    if (LCIDToLocaleName(MAKELCID(langId, SORT_DEFAULT), name, LOCALE_NAME_MAX_LENGTH, 0) > 0) {
        return parseUiLanguageCode(wideToUtf8(name));
    }
    if (GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH) > 0) {
        return parseUiLanguageCode(wideToUtf8(name));
    }
    return UiLang::En;
}

UiLang resolveUiLanguage(const std::string& configPref) {
    std::string p = toLowerAscii(trimAscii(configPref));
    if (p.empty() || p == "auto" || p == "system") {
        return detectSystemUiLanguage();
    }
    return parseUiLanguageCode(p);
}

std::string defaultTargetLanguageForUiLang(UiLang lang) {
    switch (lang) {
        case UiLang::ZhHans: return "Simplified Chinese";
        case UiLang::ZhHant: return "Traditional Chinese";
        case UiLang::Tr:     return "Turkish";
        case UiLang::Ja:     return "Japanese";
        case UiLang::Ko:     return "Korean";
        case UiLang::Es:     return "Spanish";
        case UiLang::Fr:     return "French";
        case UiLang::De:     return "German";
        case UiLang::Ru:     return "Russian";
        case UiLang::Ar:     return "Arabic";
        case UiLang::Pt:     return "Portuguese";
        case UiLang::It:     return "Italian";
        case UiLang::En:
        default:             return "English";
    }
}

std::vector<std::string> defaultSourceLanguagesForUiLang(UiLang lang) {
    if (lang == UiLang::En) {
        return { "en", "zh" };
    }
    return { "en" };
}

void applyFreshInstallLanguageDefaults(AppConfig& cfg) {
    cfg.uiLanguage = "auto";
    UiLang sys = detectSystemUiLanguage();
    cfg.targetLanguage = defaultTargetLanguageForUiLang(sys);
    cfg.sourceLanguages = defaultSourceLanguagesForUiLang(sys);
}

bool isChineseTargetLanguage(const std::string& targetLanguage) {
    std::string low = toLowerAscii(trimAscii(targetLanguage));
    return low.find("chinese") != std::string::npos || low.rfind("zh", 0) == 0;
}

std::string normalizeSourceLanguageCode(const std::string& raw) {
    std::string s = toLowerAscii(trimAscii(raw));
    for (char& c : s) if (c == '_') c = '-';
    if (s.rfind("en", 0) == 0 || s == "english") return "en";
    if (s.rfind("zh", 0) == 0 || s.find("chinese") != std::string::npos) return "zh";
    if (s.rfind("tr", 0) == 0 || s == "turkish") return "tr";
    if (s.rfind("ja", 0) == 0 || s == "japanese") return "ja";
    if (s.rfind("ko", 0) == 0 || s == "korean") return "ko";
    if (s.rfind("es", 0) == 0 || s == "spanish") return "es";
    if (s.rfind("fr", 0) == 0 || s == "french") return "fr";
    if (s.rfind("de", 0) == 0 || s == "german") return "de";
    if (s.rfind("ru", 0) == 0 || s == "russian") return "ru";
    if (s.rfind("ar", 0) == 0 || s == "arabic") return "ar";
    if (s.rfind("pt", 0) == 0 || s == "portuguese") return "pt";
    if (s.rfind("it", 0) == 0 || s == "italian") return "it";
    return {};
}

std::string sourceLanguageEnglishName(const std::string& code) {
    std::string norm = normalizeSourceLanguageCode(code);
    for (const auto& p : sourceLanguagePresets()) {
        if (norm == p.code) return p.englishName;
    }
    return code;
}

std::wstring sourceLanguageNativeLabel(const std::string& code) {
    std::string norm = normalizeSourceLanguageCode(code);
    for (const auto& p : sourceLanguagePresets()) {
        if (norm == p.code) return p.nativeLabel;
    }
    return utf8ToWide(code);
}

std::string formatSourceLanguagesForPrompt(const std::vector<std::string>& codes) {
    std::string out;
    for (const auto& c : codes) {
        std::string name = sourceLanguageEnglishName(c);
        if (name.empty()) continue;
        if (!out.empty()) out += ", ";
        out += name;
    }
    return out.empty() ? "English" : out;
}

std::wstring formatSourceLanguagesSummary(const std::vector<std::string>& codes) {
    std::wstring out;
    for (const auto& c : codes) {
        std::wstring lbl = sourceLanguageNativeLabel(c);
        if (lbl.empty()) continue;
        if (!out.empty()) out += L", ";
        out += lbl;
    }
    return out.empty() ? L"English" : out;
}

const wchar_t* preferredCjkFontForUiLang(UiLang lang) {
    switch (lang) {
        case UiLang::ZhHant: return L"Microsoft JhengHei UI";
        case UiLang::Ja:     return L"Yu Gothic UI";
        case UiLang::Ko:     return L"Malgun Gothic";
        default:             return L"Microsoft YaHei UI";
    }
}

const wchar_t* preferredLocaleForUiLang(UiLang lang) {
    switch (lang) {
        case UiLang::ZhHans: return L"zh-cn";
        case UiLang::ZhHant: return L"zh-tw";
        case UiLang::Tr:     return L"tr-tr";
        case UiLang::Ja:     return L"ja-jp";
        case UiLang::Ko:     return L"ko-kr";
        case UiLang::Es:     return L"es-es";
        case UiLang::Fr:     return L"fr-fr";
        case UiLang::De:     return L"de-de";
        case UiLang::Ru:     return L"ru-ru";
        case UiLang::Ar:     return L"ar-sa";
        case UiLang::Pt:     return L"pt-br";
        case UiLang::It:     return L"it-it";
        case UiLang::En:
        default:             return L"en-us";
    }
}

const char* trUtf8(UiLang lang, StrId id) {
    size_t li = static_cast<size_t>(lang);
    size_t si = static_cast<size_t>(id);
    if (li >= kUiLangCount) li = 0;
    if (si >= kStrCount) return "";
    const auto& tables = allTables();
    const char* s = tables[li].entries[si];
    if (s && *s) return s;
    const char* fb = tables[0].entries[si];
    return fb ? fb : "";
}

std::wstring trW(UiLang lang, StrId id) {
    return utf8ToWide(trUtf8(lang, id));
}

std::wstring trFmtW(UiLang lang, StrId id,
                    const std::wstring& a0,
                    const std::wstring& a1,
                    const std::wstring& a2) {
    std::wstring s = trW(lang, id);
    auto replaceAll = [&](const wchar_t* tok, const std::wstring& val) {
        size_t pos = 0;
        size_t tlen = wcslen(tok);
        while ((pos = s.find(tok, pos)) != std::wstring::npos) {
            s.replace(pos, tlen, val);
            pos += val.size();
        }
    };
    replaceAll(L"{0}", a0);
    replaceAll(L"{1}", a1);
    replaceAll(L"{2}", a2);
    return s;
}

std::wstring localizedModelTierBadge(UiLang lang, const std::string& modelId, const std::string& fallback) {
    if (modelId == "qwen3.5-9b-q4_k_m")      return trW(lang, StrId::ModelBadgeRecommended);
    if (modelId == "hy-mt3-7b-q4_k_m")       return trW(lang, StrId::ModelBadgeBestTranslator);
    if (modelId == "qwen3-vl-4b")            return trW(lang, StrId::ModelBadgeFastVision);
    if (modelId == "hy-mt3-1.8b-q4_k_m")     return trW(lang, StrId::ModelBadgeUltraLightMt);
    if (modelId == "qwen3.5-4b-q4_k_m")      return trW(lang, StrId::ModelBadgeBalancedLight);
    if (modelId == "qwen3-14b-q4_k_m")       return trW(lang, StrId::ModelBadgeDeepContext);
    if (modelId == "gemma-4-12b-q4_k_m")     return trW(lang, StrId::ModelBadgeHighQuality);
    if (modelId == "qwen3.5-2b-q4_k_m")      return trW(lang, StrId::ModelBadgeUltraLight);
    if (modelId == "gemma-4-26b-a4b-q4_k_m") return trW(lang, StrId::ModelBadgeFlagshipMoe);
    if (modelId == "hy-mt3-30b-a3b-q4_k_m")  return trW(lang, StrId::ModelBadgeFlagshipMt);
    return utf8ToWide(fallback);
}

std::wstring localizedModelSummary(UiLang lang, const std::string& modelId, const std::string& fallback) {
    if (modelId == "qwen3.5-9b-q4_k_m")      return trW(lang, StrId::ModelDescQwen35_9B);
    if (modelId == "hy-mt3-7b-q4_k_m")       return trW(lang, StrId::ModelDescHyMt3_7B);
    if (modelId == "qwen3-vl-4b")            return trW(lang, StrId::ModelDescQwen3Vl_4B);
    if (modelId == "hy-mt3-1.8b-q4_k_m")     return trW(lang, StrId::ModelDescHyMt3_1_8B);
    if (modelId == "qwen3.5-4b-q4_k_m")      return trW(lang, StrId::ModelDescQwen35_4B);
    if (modelId == "qwen3-14b-q4_k_m")       return trW(lang, StrId::ModelDescQwen3_14B);
    if (modelId == "gemma-4-12b-q4_k_m")     return trW(lang, StrId::ModelDescGemma4_12B);
    if (modelId == "qwen3.5-2b-q4_k_m")      return trW(lang, StrId::ModelDescQwen35_2B);
    if (modelId == "gemma-4-26b-a4b-q4_k_m") return trW(lang, StrId::ModelDescGemma4_26B);
    if (modelId == "hy-mt3-30b-a3b-q4_k_m")  return trW(lang, StrId::ModelDescHyMt3_30B);
    return utf8ToWide(fallback);
}

std::wstring localizedDictWordsLabel(UiLang lang, uint32_t headwords, const std::string& fallback) {
    if (headwords == 0) return utf8ToWide(fallback);
    if (lang == UiLang::ZhHans || lang == UiLang::ZhHant) {
        if (headwords >= 10000) {
            uint32_t tenths = (headwords + 500) / 1000;
            std::wstring s = (lang == UiLang::ZhHant) ? L"\x7D04 " : L"\x7EA6 ";
            s += std::to_wstring(tenths / 10);
            if (tenths % 10 != 0 && tenths < 100) s += L"." + std::to_wstring(tenths % 10);
            s += (lang == UiLang::ZhHant) ? L" \x842C\x8A5E" : L" \x4E07\x8BCD";
            return s;
        }
        return std::to_wstring(headwords) + ((lang == UiLang::ZhHant) ? L" \x8A5E" : L" \x8BCD");
    }
    if (lang == UiLang::Tr) {
        if (headwords >= 1000) {
            uint32_t tenths = (headwords + 50) / 100;
            std::wstring s = L"~" + std::to_wstring(tenths / 10);
            if (tenths % 10 != 0 && tenths < 1000) s += L"." + std::to_wstring(tenths % 10);
            return s + L"B s\x00F6zc\x00FCk";
        }
        return std::to_wstring(headwords) + L" s\x00F6zc\x00FCk";
    }
    return utf8ToWide(fallback);
}

std::wstring localizedDictSummary(UiLang lang, const std::string& dictId, uint32_t headwords, const std::string& fallback) {
    if (lang == UiLang::ZhHans || lang == UiLang::ZhHant) {
        bool hant = (lang == UiLang::ZhHant);
        if (dictId == "ecdict-compact") {
            return hant
                ? L"\x5FEB\x901F\x82F1\x6F22/\x82F1\x82F1\x8A5E\x5178\xFF0C\x542B\x570B\x969B\x97F3\x6A19\x3001\x8003\x8A66\x6A19\x7C64\x8207\x8A5E\x5F62\x9084\x539F\x3002"
                : L"\x5FEB\x901F\x82F1\x6C49/\x82F1\x82F1\x8BCD\x5178\xFF0C\x542B\x56FD\x9645\x97F3\x6807\x3001\x8003\x8BD5\x6807\x7B7E\x4E0E\x8BCD\x5F62\x8FD8\x539F\x3002";
        }
        if (dictId == "ecdict-full") {
            return hant
                ? L"\x5B8C\x6574 77 \x842C\x8A5E\x689D\x82F1\x8A9E\x8A5E\x5178\xFF0C\x8986\x84CB\x7F55\x898B\x5B78\x8853\x3001\x6280\x8853\x8207\x5C08\x696D\x8A5E\x5F59\x3002"
                : L"\x5B8C\x6574 77 \x4E07\x8BCD\x6761\x82F1\x8BED\x8BCD\x5178\xFF0C\x8986\x76D6\x7F55\x89C1\x5B66\x672F\x3001\x6280\x672F\x4E0E\x4E13\x4E1A\x8BCD\x6C47\x3002";
        }
        if (dictId == "cc-cedict") {
            return hant
                ? L"\x793E\x7FA4\x7DAD\x8B77\x7684\x6F22\x82F1\x8A5E\x5178\xFF0C\x540C\x6642\x652F\x63F4\x7C21\x7E41\x9AD4\x8A5E\x982D\x8207\x6F22\x8A9E\x62FC\x97F3\x3002"
                : L"\x793E\x533A\x7EF4\x62A4\x7684\x6C49\x82F1\x8BCD\x5178\xFF0C\x540C\x65F6\x652F\x6301\x7B80\x7E41\x4F53\x8BCD\x5934\x4E0E\x6C49\x8BED\x62FC\x97F3\x3002";
        }
        if (dictId.rfind("freedict-", 0) == 0) {
            return (hant ? L"FreeDict \x958B\x6E90\x96D9\x8A9E StarDict \x8A5E\x5178\xFF08"
                         : L"FreeDict \x5F00\x6E90\x53CC\x8BED StarDict \x8BCD\x5178\xFF08") +
                   localizedDictWordsLabel(lang, headwords, "") + L"\xFF09\x3002";
        }
    } else if (lang == UiLang::Tr) {
        if (dictId == "ecdict-compact") return L"IPA sesletim, s\x0131nav etiketleri ve k\x00F6k bilgisi i\x00E7" L"eren h\x0131zl\x0131 \x0130ngilizce s\x00F6zl\x00FCk.";
        if (dictId == "ecdict-full") return L"Akademik, teknik ve uzmanl\x0131k kelimelerini kapsayan 770B maddelik tam \x0130ngilizce s\x00F6zl\x00FCk.";
        if (dictId == "cc-cedict") return L"Basitle\x015Ftirilmi\x015F/Geleneksel \x00C7ince ve Pinyin destekli topluluk \x00C7ince-\x0130ngilizce s\x00F6zl\x00FC\x011F\x00FC.";
        if (dictId.rfind("freedict-", 0) == 0) {
            return L"FreeDict a\x00E7\x0131k kaynakl\x0131 iki dilli StarDict s\x00F6zl\x00FC\x011F\x00FC (" +
                   localizedDictWordsLabel(lang, headwords, "") + L").";
        }
    }
    return utf8ToWide(fallback);
}

std::wstring localizedUiLangAutoLabel(UiLang lang) {
    switch (lang) {
        case UiLang::ZhHans: return L"\x8DDF\x968F\x7CFB\x7EDF (\x81EA\x52A8)";
        case UiLang::ZhHant: return L"\x8DDF\x96A8\x7CFB\x7D71 (\x81EA\x52D5)";
        case UiLang::Tr:     return L"Sistem Varsay\x0131lan\x0131 (Otomatik)";
        case UiLang::Ja:     return L"\x30B7\x30B9\x30C6\x30E0\x65E2\x5B9A (\x81EA\x52D5)";
        case UiLang::Ko:     return L"\xC2DC\xC2A4\xD15C \xAE30\xBCF8\xAC12 (\xC790\xB3D9)";
        default:             return L"System Default (Auto)";
    }
}

std::wstring localizedDictLanguageName(UiLang lang, const std::string& isoCode) {
    std::string c = toLowerAscii(trimAscii(isoCode));
    if (c.empty() || c == "all" || c == "*") return trW(lang, StrId::DlgDictAllLanguages);

    const bool zh = (lang == UiLang::ZhHans || lang == UiLang::ZhHant);
    const bool tr = (lang == UiLang::Tr);
    struct LangNameRow {
        const char* code;
        const wchar_t* en;
        const wchar_t* zh;
        const wchar_t* tr;
    };
    static const LangNameRow kRows[] = {
        { "en", L"English",                L"\x82F1\x8BED (English)",       L"\x0130ngilizce (English)" },
        { "zh", L"Chinese (\x4E2D\x6587)", L"\x4E2D\x6587 (Chinese)",       L"\x00C7ince (\x4E2D\x6587)" },
        { "tr", L"Turkish (T\x00FCrk\x00E7" L"e)", L"\x571F\x8033\x5176\x8BED (T\x00FCrk\x00E7" L"e)", L"T\x00FCrk\x00E7" L"e" },
        { "ja", L"Japanese (\x65E5\x672C\x8A9E)", L"\x65E5\x8BED (\x65E5\x672C\x8A9E)", L"Japonca (\x65E5\x672C\x8A9E)" },
        { "ko", L"Korean (\xD55C\xAD6D\xC5B4)", L"\x97E9\x8BED (\xD55C\xAD6D\xC5B4)", L"Korece (\xD55C\xAD6D\xC5B4)" },
        { "es", L"Spanish (Espa\x00F1ol)", L"\x897F\x73ED\x7259\x8BED (Espa\x00F1ol)", L"\x0130spanyolca (Espa\x00F1ol)" },
        { "fr", L"French (Fran\x00E7" L"ais)", L"\x6CD5\x8BED (Fran\x00E7" L"ais)", L"Frans\x0131zca (Fran\x00E7" L"ais)" },
        { "de", L"German (Deutsch)",       L"\x5FB7\x8BED (Deutsch)",       L"Almanca (Deutsch)" },
        { "ru", L"Russian (\x0420\x0443\x0441\x0441\x043A\x0438\x0439)", L"\x4FC4\x8BED (\x0420\x0443\x0441\x0441\x043A\x0438\x0439)", L"Rus\x00E7" L"a (\x0420\x0443\x0441\x0441\x043A\x0438\x0439)" },
        { "ar", L"Arabic (\x0627\x0644\x0639\x0631\x0628\x064A\x0629)", L"\x963F\x62C9\x4F2F\x8BED (\x0627\x0644\x0639\x0631\x0628\x064A\x0629)", L"Arap\x00E7" L"a (\x0627\x0644\x0639\x0631\x0628\x064A\x0629)" },
        { "pt", L"Portuguese (Portugu\x00EAs)", L"\x8461\x8404\x7259\x8BED (Portugu\x00EAs)", L"Portekizce (Portugu\x00EAs)" },
        { "it", L"Italian (Italiano)",     L"\x610F\x5927\x5229\x8BED (Italiano)", L"\x0130talyanca (Italiano)" },
        { "nl", L"Dutch (Nederlands)",     L"\x8377\x5170\x8BED (Nederlands)", L"Felemenk\x00E7" L"e (Nederlands)" },
        { "pl", L"Polish (Polski)",        L"\x6CE2\x5170\x8BED (Polski)",  L"Leh\x00E7" L"e (Polski)" },
        { "sv", L"Swedish (Svenska)",      L"\x745E\x5178\x8BED (Svenska)", L"\x0130sve\x00E7\x00E7" L"e (Svenska)" },
        { "el", L"Greek (\x0395\x03BB\x03BB\x03B7\x03BD\x03B9\x03BA\x03AC)", L"\x5E0C\x814A\x8BED (Greek)", L"Yunanca (Greek)" },
        { "hi", L"Hindi (\x0939\x093F\x0928\x094D\x0926\x0940)", L"\x5370\x5730\x8BED (Hindi)", L"Hint\x00E7" L"e (Hindi)" },
        { "cs", L"Czech (\x010C" L"e\x0161tina)", L"\x6377\x514B\x8BED (Czech)", L"\x00C7" L"ek\x00E7" L"e (Czech)" },
        { "fi", L"Finnish (Suomi)",        L"\x82AC\x5170\x8BED (Suomi)",   L"Fince (Suomi)" },
        { "hu", L"Hungarian (Magyar)",     L"\x5308\x7259\x5229\x8BED (Magyar)", L"Macarca (Magyar)" },
        { "da", L"Danish (Dansk)",         L"\x4E39\x9EA6\x8BED (Dansk)",   L"Danca (Dansk)" },
        { "no", L"Norwegian (Norsk)",      L"\x632A\x5A01\x8BED (Norsk)",   L"Norve\x00E7\x00E7" L"e (Norsk)" },
        { "ro", L"Romanian (Rom\x00E2n\x0103)", L"\x7F57\x9A6C\x5C3C\x4E9A\x8BED (Rom\x00E2n\x0103)", L"Rumence (Rom\x00E2n\x0103)" },
        { "uk", L"Ukrainian (\x0423\x043A\x0440\x0430\x0457\x043D\x0441\x044C\x043A\x0430)", L"\x4E4C\x514B\x5170\x8BED (Ukrainian)", L"Ukraynaca (Ukrainian)" },
        { "bg", L"Bulgarian (\x0411\x044A\x043B\x0433\x0430\x0440\x0441\x043A\x0438)", L"\x4FDD\x52A0\x5229\x4E9A\x8BED (Bulgarian)", L"Bulgarca (Bulgarian)" },
        { "ca", L"Catalan (Catal\x00E0)",  L"\x52A0\x6CF0\x7F57\x5C3C\x4E9A\x8BED (Catal\x00E0)", L"Katalanca (Catal\x00E0)" },
        { "id", L"Indonesian (Bahasa Indonesia)", L"\x5370\x5C3C\x8BED (Indonesian)", L"Endonezce (Indonesian)" },
        { "la", L"Latin (Latina)",         L"\x62C9\x4E01\x8BED (Latina)",  L"Latince (Latina)" },
        { "hr", L"Croatian (Hrvatski)",    L"\x514B\x7F57\x5730\x4E9A\x8BED (Hrvatski)", L"H\x0131rvat\x00E7" L"a (Hrvatski)" },
        { "sk", L"Slovak (Sloven\x010Dina)", L"\x65AF\x6D1B\x4F10\x514B\x8BED (Slovak)", L"Slovak\x00E7" L"a (Slovak)" },
        { "sl", L"Slovenian (Sloven\x0161\x010Dina)", L"\x65AF\x6D1B\x6587\x5C3C\x4E9A\x8BED (Slovenian)", L"Slovence (Slovenian)" },
        { "sr", L"Serbian (\x0421\x0440\x043F\x0441\x043A\x0438)", L"\x585E\x5C14\x7EF4\x4E9A\x8BED (Serbian)", L"S\x0131rp\x00E7" L"a (Serbian)" },
        { "lt", L"Lithuanian (Lietuvi\x0173)", L"\x7ACB\x9676\x5B9B\x8BED (Lithuanian)", L"Litvanca (Lithuanian)" },
        { "vi", L"Vietnamese (Ti\x1EBFng Vi\x1EC7t)", L"\x8D8A\x5357\x8BED (Vietnamese)", L"Vietnamca (Vietnamese)" },
        { "ku", L"Kurdish (Kurd\x00EE)",   L"\x5E93\x5C14\x5FB7\x8BED (Kurdish)", L"K\x00FCrt\x00E7" L"e (Kurd\x00EE)" },
        { "af", L"Afrikaans",              L"\x5357\x975E\x8377\x5170\x8BED (Afrikaans)", L"Afrikaanca" },
        { "ga", L"Irish (Gaeilge)",        L"\x7231\x5C14\x5170\x8BED (Gaeilge)", L"\x0130rlandaca (Gaeilge)" },
        { "cy", L"Welsh (Cymraeg)",        L"\x5A01\x5C14\x58EB\x8BED (Cymraeg)", L"Galce (Cymraeg)" },
        { "is", L"Icelandic (\x00CDslenska)", L"\x51B0\x5C9B\x8BED (\x00CDslenska)", L"\x0130zlandaca (\x00CDslenska)" },
        { "eo", L"Esperanto",              L"\x4E16\x754C\x8BED (Esperanto)", L"Esperanto" },
        { "br", L"Breton (Brezhoneg)",     L"\x5E03\x5217\x5854\x5C3C\x8BED (Breton)", L"Bretonca (Brezhoneg)" },
        { "gd", L"Scottish Gaelic (G\x00E0idhlig)", L"\x82CF\x683C\x5170\x76D6\x5C14\x8BED (Gaelic)", L"\x0130sko\x00E7 Galcesi (G\x00E0idhlig)" },
        { "oc", L"Occitan",                L"\x5965\x514B\x8BED (Occitan)", L"Oksitanca (Occitan)" },
        { "sw", L"Swahili (Kiswahili)",    L"\x65AF\x74E6\x5E0C\x91CC\x8BED (Swahili)", L"Svahili (Kiswahili)" },
        { "et", L"Estonian (Eesti)",       L"\x7231\x6C99\x5C3C\x4E9A\x8BED (Estonian)", L"Estonca (Eesti)" },
        { "lv", L"Latvian (Latvie\x0161u)", L"\x62C9\x8131\x7EF4\x4E9A\x8BED (Latvian)", L"Letonca (Latvie\x0161u)" },
        { "mk", L"Macedonian (\x041C\x0430\x043A\x0435\x0434\x043E\x043D\x0441\x043A\x0438)", L"\x9A6C\x5176\x987F\x8BED (Macedonian)", L"Makedonca (Macedonian)" },
        { "mg", L"Malagasy",               L"\x9A6C\x8FBE\x52A0\x65AF\x52A0\x8BED (Malagasy)", L"Malga\x015F\x00E7" L"a (Malagasy)" },
        { "nn", L"Norwegian Nynorsk",      L"\x632A\x5A01\x8BED (\x5C3C\x8BFA\x65AF\x514B)", L"Norve\x00E7\x00E7" L"e (Nynorsk)" },
        { "sa", L"Sanskrit (\x0938\x0902\x0938\x094D\x0915\x0943\x0924\x092E\x094D)", L"\x68B5\x8BED (Sanskrit)", L"Sanskrit\x00E7" L"e (Sanskrit)" },
        { "wo", L"Wolof",                  L"\x6C83\x6D1B\x592B\x8BED (Wolof)", L"Volof\x00E7" L"a (Wolof)" },
        { "ast", L"Asturian (Asturianu)",  L"\x963F\x65AF\x56FE\x91CC\x4E9A\x65AF\x8BED (Asturian)", L"Asturyasca (Asturianu)" },
        { "kha", L"Khasi",                 L"\x5361\x897F\x8BED (Khasi)", L"Khasi dili (Khasi)" },
        { "rom", L"Romani",                L"\x7F57\x59C6\x8BED (Romani)", L"Romanca (Romani)" },
        { "fa", L"Persian (\x0641\x0627\x0631\x0633\x06CC)", L"\x6CE2\x65AF\x8BED (Persian)", L"Fars\x00E7" L"a (Persian)" },
        { "he", L"Hebrew (\x05E2\x05D1\x05E8\x05D9\x05EA)", L"\x5E0C\x4F2F\x6765\x8BED (Hebrew)", L"\x0130branice (Hebrew)" },
        { "th", L"Thai (\x0E44\x0E17\x0E22)", L"\x6CF0\x8BED (Thai)", L"Tayca (Thai)" },
        { "ms", L"Malay (Bahasa Melayu)",  L"\x9A6C\x6765\x8BED (Malay)", L"Malayca (Malay)" },
        { "sq", L"Albanian (Shqip)",       L"\x963F\x5C14\x5DF4\x5C3C\x4E9A\x8BED (Albanian)", L"Arnavut\x00E7" L"a (Shqip)" },
        { "bs", L"Bosnian (Bosanski)",     L"\x6CE2\x65AF\x5C3C\x4E9A\x8BED (Bosnian)", L"Bo\x015Fnak\x00E7" L"a (Bosanski)" },
        { "eu", L"Basque (Euskara)",       L"\x5DF4\x65AF\x514B\x8BED (Basque)", L"Bask\x00E7" L"a (Euskara)" },
        { "gl", L"Galician (Galego)",      L"\x52A0\x5229\x897F\x4E9A\x8BED (Galician)", L"Gali\x00E7yaca (Galego)" },
    };
    for (const auto& r : kRows) {
        if (c == r.code) {
            if (zh) return r.zh;
            if (tr) return r.tr;
            return r.en;
        }
    }
    std::string up = c;
    for (char& ch : up) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return utf8ToWide(up);
}

} // namespace hoverdict
