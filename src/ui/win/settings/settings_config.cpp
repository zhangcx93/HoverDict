#include "ui/win/settings_window.h"
#include "ui/settings_presets.h"
#include "common/fs_utils.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstdlib>

namespace hoverdict {

using namespace settings_ui;

namespace {

std::string normOrDefault(const std::string& s, const char* def) {
    std::string t = trimAscii(s);
    return t.empty() ? std::string(def) : t;
}

int clampHoldMs(int raw) {
    return std::max(50, std::min(2000, raw > 0 ? raw : 200));
}

template <typename Vec, typename Pred>
int findPresetIdx(const Vec& presets, Pred&& match, int fallback = 0) {
    for (size_t i = 0; i < presets.size(); ++i) {
        if (match(presets[i])) return static_cast<int>(i);
    }
    return fallback;
}

int findShortcutIdx(const std::vector<int>& vks) {
    return findPresetIdx(shortcutPresets(), [&](const auto& p) { return p.vks == vks; });
}

int findParaDragIdx(const std::vector<int>& vks) {
    const auto& presets = paraDragPresets();
    return findPresetIdx(presets, [&](const auto& p) { return p.vks == vks; },
                         vks.empty() ? static_cast<int>(presets.size()) - 1 : 0);
}

int findParaShortcutIdx(const std::vector<int>& vks) {
    const auto& presets = paraShortcutPresets();
    return findPresetIdx(presets, [&](const auto& p) { return p.vks == vks; },
                         vks.empty() ? static_cast<int>(presets.size()) - 1 : 0);
}

int findCaptionShortcutIdx(const std::vector<int>& vks) {
    const auto& presets = captionShortcutPresets();
    return findPresetIdx(presets, [&](const auto& p) { return p.vks == vks; },
                         vks.empty() ? static_cast<int>(presets.size()) - 1 : 0);
}

int findUiLangIdx(const std::string& code) {
    std::string low = toLowerAscii(code);
    return findPresetIdx(uiLanguagePresets(), [&](const auto& p) { return toLowerAscii(p.code) == low; });
}

int findTargetLangIdx(const std::string& val) {
    std::string low = toLowerAscii(val);
    return findPresetIdx(targetLanguagePresets(), [&](const auto& p) { return toLowerAscii(p.value) == low; });
}

int findCapTransFontIdx(const std::string& val) {
    const std::string lo = toLowerAscii(trimAscii(val));
    if (lo == "yellow") return 1;
    if (lo == "cyan")   return 2;
    if (lo == "green")  return 3;
    return 0;
}

const char* capTransFontKeyForIdx(int idx) {
    if (idx == 1) return "yellow";
    if (idx == 2) return "cyan";
    if (idx == 3) return "green";
    return "white";
}

int findCapTransBgIdx(const std::string& val) {
    const std::string lo = toLowerAscii(trimAscii(val));
    if (lo == "pill")   return 1;
    if (lo == "shadow") return 2;
    return 0;
}

const char* capTransBgKeyForIdx(int idx) {
    if (idx == 1) return "pill";
    if (idx == 2) return "shadow";
    return "outline";
}

std::vector<std::string> normSourceLangs(const std::vector<std::string>& raw) {
    std::vector<std::string> out;
    for (const auto& s : raw) {
        std::string n = normalizeSourceLanguageCode(s);
        if (!n.empty() && std::find(out.begin(), out.end(), n) == out.end()) out.push_back(n);
    }
    if (out.empty()) out.push_back("en");
    return out;
}

bool externalProfileDiffers(const AiConfig& a, const AiConfig& b) {
    return normOrDefault(a.externalEndpoint, "http://127.0.0.1:11434/v1/chat/completions") !=
               normOrDefault(b.externalEndpoint, "http://127.0.0.1:11434/v1/chat/completions") ||
           trimAscii(a.externalModel) != trimAscii(b.externalModel) ||
           trimAscii(a.externalTranslateEndpoint) != trimAscii(b.externalTranslateEndpoint) ||
           trimAscii(a.externalTranslateModel) != trimAscii(b.externalTranslateModel) ||
           trimAscii(a.externalApiKey) != trimAscii(b.externalApiKey) ||
           normOrDefault(toLowerAscii(a.externalAsrMode), "builtin") !=
               normOrDefault(toLowerAscii(b.externalAsrMode), "builtin") ||
           trimAscii(a.externalAsrEndpoint) != trimAscii(b.externalAsrEndpoint) ||
           trimAscii(a.externalAsrModel) != trimAscii(b.externalAsrModel) ||
           trimAscii(a.externalAsrApiKey) != trimAscii(b.externalAsrApiKey) ||
           normOrDefault(toLowerAscii(a.externalTtsMode), "system") !=
               normOrDefault(toLowerAscii(b.externalTtsMode), "system") ||
           trimAscii(a.externalTtsEndpoint) != trimAscii(b.externalTtsEndpoint) ||
           trimAscii(a.externalTtsModel) != trimAscii(b.externalTtsModel) ||
           trimAscii(a.externalTtsVoice) != trimAscii(b.externalTtsVoice) ||
           trimAscii(a.externalTtsApiKey) != trimAscii(b.externalTtsApiKey) ||
           a.externalTtsSpeed != b.externalTtsSpeed;
}

bool cloudProfileDiffers(const AiConfig& a, const AiConfig& b) {
    const CloudApiMode ma = inferCloudApiMode(a);
    const CloudApiMode mb = inferCloudApiMode(b);
    if (ma != mb) return true;
    if (trimAscii(a.cloudApiKey) != trimAscii(b.cloudApiKey) ||
        trimAscii(a.geminiApiKey) != trimAscii(b.geminiApiKey) ||
        toLowerAscii(trimAscii(a.geminiTranslateOption)) != toLowerAscii(trimAscii(b.geminiTranslateOption)) ||
        trimAscii(a.geminiTtsVoice) != trimAscii(b.geminiTtsVoice) ||
        a.geminiTtsSpeed != b.geminiTtsSpeed ||
        a.geminiTtsStyle != b.geminiTtsStyle ||
        trimAscii(a.bailianApiKey) != trimAscii(b.bailianApiKey) ||
        toLowerAscii(trimAscii(a.bailianTranslateOption)) != toLowerAscii(trimAscii(b.bailianTranslateOption)) ||
        trimAscii(a.bailianTtsVoice) != trimAscii(b.bailianTtsVoice) ||
        a.bailianTtsSpeed != b.bailianTtsSpeed ||
        a.bailianTtsPitch != b.bailianTtsPitch ||
        trimAscii(a.openaiApiKey) != trimAscii(b.openaiApiKey) ||
        trimAscii(a.openaiTtsVoice) != trimAscii(b.openaiTtsVoice) ||
        a.openaiTtsSpeed != b.openaiTtsSpeed ||
        a.openaiTtsStyle != b.openaiTtsStyle ||
        trimAscii(a.customCloudEndpoint) != trimAscii(b.customCloudEndpoint) ||
        trimAscii(a.customCloudModel) != trimAscii(b.customCloudModel) ||
        trimAscii(a.customCloudApiKey) != trimAscii(b.customCloudApiKey) ||
        a.customCloudFastPipeline != b.customCloudFastPipeline ||
        trimAscii(a.customCloudTranslateModel) != trimAscii(b.customCloudTranslateModel) ||
        trimAscii(a.customCloudDecisionModel) != trimAscii(b.customCloudDecisionModel) ||
        trimAscii(a.customCloudTtsModel) != trimAscii(b.customCloudTtsModel) ||
        trimAscii(a.customCloudTtsVoice) != trimAscii(b.customCloudTtsVoice) ||
        a.customCloudTtsSpeed != b.customCloudTtsSpeed) {
        return true;
    }
    if (officialCloudModeHasTranslateOptions(ma)) {
        return toLowerAscii(trimAscii(a.cloudTranslateModel)) != toLowerAscii(trimAscii(b.cloudTranslateModel));
    }
    if (ma != CloudApiMode::Custom) return false;
    return trimAscii(a.cloudEndpoint) != trimAscii(b.cloudEndpoint) ||
           trimAscii(a.cloudModel) != trimAscii(b.cloudModel) ||
           a.cloudFastPipeline != b.cloudFastPipeline ||
           trimAscii(a.cloudTranslateModel) != trimAscii(b.cloudTranslateModel) ||
           trimAscii(a.cloudDecisionModel) != trimAscii(b.cloudDecisionModel);
}

} // namespace

void SettingsWindow::refreshInstalledModels() {
    if (!modelMgr_) return;
    startStorageScan(true, false);
}

const InstalledModel* SettingsWindow::findInstalledById(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const auto& m : installedModels_) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

bool SettingsWindow::addDictionaryPath(const std::string& rawPath) {
    if (rawPath.empty()) return false;
    std::string norm = rawPath;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    std::string normLow = toLowerAscii(norm);
    for (const auto& d : dicts_) {
        std::string dn = d.path;
        std::replace(dn.begin(), dn.end(), '\\', '/');
        if (toLowerAscii(dn) == normLow) return false;
    }
    dicts_.push_back({ norm, 0 });
    if (selectedDictIdx_ < 0) selectedDictIdx_ = 0;
    invalidateDirtyCache();
    startStorageScan(false, true);
    return true;
}

std::vector<std::string> SettingsWindow::dictPaths() const {
    std::vector<std::string> out;
    out.reserve(dicts_.size());
    for (const auto& d : dicts_) out.push_back(d.path);
    return out;
}

void SettingsWindow::populateFromConfig(const AppConfig& cfg) {
    bool prevSuppress = suppressEditChange_;
    suppressEditChange_ = true;

    installedModels_.clear();
    totalStorageBytes_ = 0;
    userPickedBuiltinModel_ = false;
    touchpadCaps_ = platform::detectTouchpadCapabilities();
    trackpadLookupGesture_ = cfg.trackpadLookupGesture;

    shortcutIdx_ = findShortcutIdx(cfg.shortcutVks);
    paraEnabled_ = cfg.paragraphTranslateEnabled;
    paraDragIdx_ = findParaDragIdx(cfg.paragraphDragVks);
    paraShortcutIdx_ = findParaShortcutIdx(cfg.paragraphShortcutVks);
    captionShortcutIdx_ = findCaptionShortcutIdx(cfg.captionShortcutVks);
    ui::setEditTextUtf8(edHoldMs_, std::to_string(cfg.holdMs));
    launchAtStartup_ = cfg.launchAtStartup;
    startMinimized_ = cfg.startMinimized;
    runAsAdmin_ = cfg.runAsAdmin;
    historyEnabled_ = cfg.historyEnabled;
    highlightWord_ = cfg.highlightPickedWord;
    autoCheckUpdates_ = cfg.autoCheckUpdates;
    themeIdx_ = (cfg.theme == "dark") ? 1 : (cfg.theme == "light" ? 2 : 0);
    capTransFontIdx_ = findCapTransFontIdx(cfg.captionTransFontColor);
    capTransBgIdx_ = findCapTransBgIdx(cfg.captionTransBgStyle);
    autoRead_ = cfg.autoReadOnHover;
    autoDismiss_ = cfg.autoDismissOnLeave;
    ttsAccentIdx_ = (toLowerAscii(cfg.ttsAccent) == "uk") ? 1 : 0;
    ttsProviderIdx_ = (toLowerAscii(cfg.ttsProvider) == "cloud") ? 1 : 0;
    ui::setEditTextUtf8(edTtsCloudModel_, cfg.ttsCloudModel);
    ui::setEditTextUtf8(edTtsCloudVoice_, cfg.ttsCloudVoice);

    targetLangIdx_ = findTargetLangIdx(cfg.targetLanguage);
    uiLangIdx_ = findUiLangIdx(cfg.uiLanguage);
    uiLang_ = resolveUiLanguage(cfg.uiLanguage);
    surface_.setUiLanguage(uiLang_);
    updateEditCueBanners();

    sourceLanguages_ = normSourceLangs(cfg.sourceLanguages);
    dicts_.clear();
    dicts_.reserve(cfg.dictionaries.size());
    for (const auto& p : cfg.dictionaries) dicts_.push_back({ p, 0 });
    selectedDictIdx_ = dicts_.empty() ? -1 : 0;
    dictMatchModeIdx_ = (toLowerAscii(trimAscii(cfg.dictMatchMode)) == "first") ? 0 : 1;

    activeProvider_ = cfg.ai.effectiveProvider();
    cloudApiMode_ = inferCloudApiMode(cfg.ai);
    geminiTransIdx_ = findOfficialCloudTranslateOptionIdx(cfg, cloudApiMode_);
    extVisionOn_ = cfg.ai.externalVisionEnabled;
    extAsrModeIdx_ = (toLowerAscii(trimAscii(cfg.ai.externalAsrMode)) == "external") ? 1 : 0;
    const std::string extTts = toLowerAscii(trimAscii(cfg.ai.externalTtsMode));
    extTtsModeIdx_ = (extTts == "external") ? 2 : (extTts == "builtin" ? 1 : 0);
    cloudVisionOn_ = cfg.ai.cloudVisionEnabled;
    cloudFastPipeline_ = cfg.ai.cloudFastPipeline;

    selectedVisionId_ = cfg.ai.activeVisionModelId;
    selectedTranslateId_ = cfg.ai.activeTranslateModelId;
    selectedSpeechId_ = cfg.ai.activeSpeechModelId;
    selectedTtsId_ = cfg.ai.activeTtsModelId;

    syncExternalEditsFromConfig();
    syncCloudEditsFromConfig();
    suppressEditChange_ = prevSuppress;
    invalidateDirtyCache();
    startStorageScan(modelMgr_ != nullptr, !dicts_.empty());
}

void SettingsWindow::syncEditToWorkingConfig(int editId) {
    switch (editId) {
        case IDE_HOLD_MS: {
            const std::string s = ui::getEditTextUtf8(edHoldMs_);
            workingCfg_.holdMs = clampHoldMs(std::atoi(s.c_str()));
            break;
        }
        case IDE_EXT_ENDPOINT:     workingCfg_.ai.externalEndpoint = ui::getEditTextUtf8(edExtEndpoint_); break;
        case IDE_EXT_MODEL:        workingCfg_.ai.externalModel = ui::getEditTextUtf8(edExtModel_); break;
        case IDE_EXT_TRANS_EP:     workingCfg_.ai.externalTranslateEndpoint = ui::getEditTextUtf8(edExtTransEp_); break;
        case IDE_EXT_TRANS_MODEL:  workingCfg_.ai.externalTranslateModel = ui::getEditTextUtf8(edExtTransModel_); break;
        case IDE_EXT_KEY:          workingCfg_.ai.externalApiKey = ui::getEditTextUtf8(edExtApiKey_); break;
        case IDE_EXT_ASR_ENDPOINT: workingCfg_.ai.externalAsrEndpoint = ui::getEditTextUtf8(edExtAsrEp_); break;
        case IDE_EXT_ASR_MODEL:    workingCfg_.ai.externalAsrModel = ui::getEditTextUtf8(edExtAsrModel_); break;
        case IDE_EXT_TTS_ENDPOINT: workingCfg_.ai.externalTtsEndpoint = ui::getEditTextUtf8(edExtTtsEp_); break;
        case IDE_EXT_TTS_MODEL:    workingCfg_.ai.externalTtsModel = ui::getEditTextUtf8(edExtTtsModel_); break;
        case IDE_EXT_TTS_VOICE:    workingCfg_.ai.externalTtsVoice = ui::getEditTextUtf8(edExtTtsVoice_); break;
        case IDE_CLOUD_ENDPOINT:
            workingCfg_.ai.cloudEndpoint = ui::getEditTextUtf8(edCloudEndpoint_);
            if (cloudApiMode_ == CloudApiMode::Custom) workingCfg_.ai.customCloudEndpoint = workingCfg_.ai.cloudEndpoint;
            break;
        case IDE_CLOUD_MODEL:
            workingCfg_.ai.cloudModel = ui::getEditTextUtf8(edCloudModel_);
            if (cloudApiMode_ == CloudApiMode::Custom) workingCfg_.ai.customCloudModel = workingCfg_.ai.cloudModel;
            break;
        case IDE_CLOUD_KEY: {
            const std::string key = ui::getEditTextUtf8(edCloudApiKey_);
            workingCfg_.ai.cloudApiKey = key;
            setCloudApiKeyForMode(workingCfg_.ai, cloudApiMode_, key);
            break;
        }
        case IDE_CLOUD_TRANS_MODEL:
            workingCfg_.ai.cloudTranslateModel = ui::getEditTextUtf8(edCloudTransModel_);
            if (cloudApiMode_ == CloudApiMode::Custom) workingCfg_.ai.customCloudTranslateModel = workingCfg_.ai.cloudTranslateModel;
            break;
        case IDE_CLOUD_DECISION_MODEL:
            workingCfg_.ai.cloudDecisionModel = ui::getEditTextUtf8(edCloudDecisionModel_);
            if (cloudApiMode_ == CloudApiMode::Custom) workingCfg_.ai.customCloudDecisionModel = workingCfg_.ai.cloudDecisionModel;
            break;
        case IDE_TTS_CLOUD_MODEL:
            workingCfg_.ttsCloudModel = ui::getEditTextUtf8(edTtsCloudModel_);
            if (cloudApiMode_ == CloudApiMode::Custom) workingCfg_.ai.customCloudTtsModel = workingCfg_.ttsCloudModel;
            break;
        case IDE_TTS_CLOUD_VOICE:
            workingCfg_.ttsCloudVoice = ui::getEditTextUtf8(edTtsCloudVoice_);
            if (cloudApiMode_ == CloudApiMode::Custom) workingCfg_.ai.customCloudTtsVoice = workingCfg_.ttsCloudVoice;
            break;
        default:
            break;
    }
}

void SettingsWindow::syncExternalEditsFromConfig() {
    bool prev = suppressEditChange_;
    suppressEditChange_ = true;
    ui::setEditTextUtf8(edExtEndpoint_, normOrDefault(workingCfg_.ai.externalEndpoint, "http://127.0.0.1:11434/v1/chat/completions"));
    ui::setEditTextUtf8(edExtModel_, workingCfg_.ai.externalModel);
    ui::setEditTextUtf8(edExtTransEp_, workingCfg_.ai.externalTranslateEndpoint);
    ui::setEditTextUtf8(edExtTransModel_, workingCfg_.ai.externalTranslateModel);
    ui::setEditTextUtf8(edExtApiKey_, workingCfg_.ai.externalApiKey);
    ui::setEditTextUtf8(edExtAsrEp_, workingCfg_.ai.externalAsrEndpoint);
    ui::setEditTextUtf8(edExtAsrModel_, workingCfg_.ai.externalAsrModel);
    ui::setEditTextUtf8(edExtTtsEp_, workingCfg_.ai.externalTtsEndpoint);
    ui::setEditTextUtf8(edExtTtsModel_, workingCfg_.ai.externalTtsModel);
    ui::setEditTextUtf8(edExtTtsVoice_, workingCfg_.ai.externalTtsVoice);
    suppressEditChange_ = prev;
}

void SettingsWindow::syncCloudEditsFromConfig() {
    bool prev = suppressEditChange_;
    suppressEditChange_ = true;
    ui::setEditTextUtf8(edCloudEndpoint_, workingCfg_.ai.cloudEndpoint);
    ui::setEditTextUtf8(edCloudModel_, workingCfg_.ai.cloudModel);
    ui::setEditTextUtf8(edCloudApiKey_, workingCfg_.ai.cloudApiKey);
    ui::setEditTextUtf8(edCloudTransModel_, workingCfg_.ai.cloudTranslateModel);
    ui::setEditTextUtf8(edCloudDecisionModel_, workingCfg_.ai.cloudDecisionModel);
    ui::setEditTextUtf8(edTtsCloudModel_, workingCfg_.ttsCloudModel);
    ui::setEditTextUtf8(edTtsCloudVoice_, workingCfg_.ttsCloudVoice);
    updateCloudApiKeyCue();
    suppressEditChange_ = prev;
}

void SettingsWindow::applyBuiltinSelectionToWorkingConfig() {
    ModelManager::applyLocalModelSelection(workingCfg_, findInstalledById(selectedVisionId_),
                                           findInstalledById(selectedTranslateId_));
}

AppConfig SettingsWindow::buildDraftConfig() const {
    AppConfig cfg = workingCfg_;
    cfg.ai.externalAsrMode = (extAsrModeIdx_ == 1) ? "external" : "builtin";
    cfg.ai.externalTtsMode = (extTtsModeIdx_ == 2) ? "external" : (extTtsModeIdx_ == 1 ? "builtin" : "system");
    if (activeProvider_ == AiProvider::CloudApi) {
        if (cloudApiMode_ != CloudApiMode::Custom) {
            applyOfficialCloudApiMode(cfg.ai, cloudApiMode_);
            if (officialCloudModeHasTranslateOptions(cloudApiMode_)) {
                applyOfficialCloudTranslateOption(cfg, cloudApiMode_, geminiTransIdx_);
            } else {
                cfg.captionUseLiveTranslate = false;
            }
        } else {
            cfg.ai.cloudApiMode         = "custom";
            cfg.ai.cloudFastPipeline    = cloudFastPipeline_;
            cfg.captionUseLiveTranslate = false;
        }
        stashCloudProfile(cfg, cloudApiMode_);
    }
    cfg.ai.externalVisionEnabled = extVisionOn_;
    cfg.ai.cloudVisionEnabled    = cloudVisionOn_;

    const auto& presets = shortcutPresets();
    if (shortcutIdx_ >= 0 && shortcutIdx_ < static_cast<int>(presets.size())) cfg.shortcutVks = presets[shortcutIdx_].vks;

    cfg.paragraphTranslateEnabled = paraEnabled_;
    const auto& dragPresets = paraDragPresets();
    if (paraDragIdx_ >= 0 && paraDragIdx_ < static_cast<int>(dragPresets.size())) {
        cfg.paragraphDragVks = dragPresets[paraDragIdx_].vks;
    }
    const auto& paraShortPresets = paraShortcutPresets();
    if (paraShortcutIdx_ >= 0 && paraShortcutIdx_ < static_cast<int>(paraShortPresets.size())) {
        cfg.paragraphShortcutVks = paraShortPresets[paraShortcutIdx_].vks;
    }
    const auto& capShortPresets = captionShortcutPresets();
    if (captionShortcutIdx_ >= 0 && captionShortcutIdx_ < static_cast<int>(capShortPresets.size())) {
        cfg.captionShortcutVks = capShortPresets[captionShortcutIdx_].vks;
    }

    cfg.holdMs = clampHoldMs(cfg.holdMs);
    cfg.theme = (themeIdx_ == 1) ? "dark" : (themeIdx_ == 2 ? "light" : "auto");
    cfg.captionTransFontColor = capTransFontKeyForIdx(capTransFontIdx_);
    cfg.captionTransBgStyle = capTransBgKeyForIdx(capTransBgIdx_);

    const auto& uiLangs = uiLanguagePresets();
    if (uiLangIdx_ >= 0 && uiLangIdx_ < static_cast<int>(uiLangs.size())) cfg.uiLanguage = uiLangs[uiLangIdx_].code;
    cfg.sourceLanguages = sourceLanguages_.empty() ? std::vector<std::string>{ "en" } : sourceLanguages_;

    const auto& langs = targetLanguagePresets();
    if (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size())) cfg.targetLanguage = langs[targetLangIdx_].value;

    cfg.ttsAccent = (ttsAccentIdx_ == 1) ? "uk" : "us";
    cfg.ttsProvider = (ttsProviderIdx_ == 1) ? "cloud" : "system";
    if (activeProvider_ == AiProvider::CloudApi && cloudApiMode_ == CloudApiMode::Custom) {
        cfg.ai.customCloudTtsModel = cfg.ttsCloudModel;
        cfg.ai.customCloudTtsVoice = cfg.ttsCloudVoice;
    } else if (activeProvider_ == AiProvider::CloudApi) {
        if (cloudApiMode_ == CloudApiMode::GeminiOfficial)       cfg.ttsCloudVoice = cfg.ai.geminiTtsVoice;
        else if (cloudApiMode_ == CloudApiMode::BailianOfficial) cfg.ttsCloudVoice = cfg.ai.bailianTtsVoice;
        else if (cloudApiMode_ == CloudApiMode::OpenAiOfficial)  cfg.ttsCloudVoice = cfg.ai.openaiTtsVoice;
    }
    cfg.launchAtStartup = launchAtStartup_;
    cfg.startMinimized = startMinimized_;
    cfg.runAsAdmin = runAsAdmin_;
    cfg.historyEnabled = historyEnabled_;
    cfg.highlightPickedWord = highlightWord_;
    cfg.autoCheckUpdates = autoCheckUpdates_;
    cfg.trackpadLookupGesture = trackpadLookupGesture_;
    cfg.autoReadOnHover = autoRead_;
    cfg.autoDismissOnLeave = autoDismiss_;
    cfg.dictionaries = dictPaths();
    cfg.dictMatchMode = (dictMatchModeIdx_ == 0) ? "first" : "all";

    cfg.ai.provider = aiProviderToString(activeProvider_);
    cfg.ai.activeSpeechModelId = selectedSpeechId_;
    cfg.ai.activeTtsModelId = selectedTtsId_;

    if (activeProvider_ == AiProvider::Off) {
        cfg.ai.enabled = false;
        cfg.ai.mode = "off";
        cfg.ai.managedLlama.autoStart = cfg.ai.managedLlama.translateAutoStart = false;
    } else if (activeProvider_ == AiProvider::CloudApi) {
        cfg.ai.enabled = true;
        cfg.ai.mode = "openai_api";
        cfg.ai.managedLlama.autoStart = cfg.ai.managedLlama.translateAutoStart = false;
    } else if (activeProvider_ == AiProvider::ExternalLocal) {
        cfg.ai.enabled = true;
        cfg.ai.managedLlama.autoStart = cfg.ai.managedLlama.translateAutoStart = false;
        bool isSplit = !cfg.ai.externalTranslateModel.empty() &&
                       (cfg.ai.externalTranslateModel != cfg.ai.externalModel ||
                        (!cfg.ai.externalTranslateEndpoint.empty() && cfg.ai.externalTranslateEndpoint != cfg.ai.externalEndpoint));
        cfg.ai.mode = isSplit ? "local_split" : "local_vlm";
    } else {
        ModelManager::applyLocalModelSelection(cfg, findInstalledById(selectedVisionId_),
                                               findInstalledById(selectedTranslateId_));
    }
    return cfg;
}

AppConfig SettingsWindow::buildFinalConfig() {
    workingCfg_ = buildDraftConfig();
    return workingCfg_;
}

void SettingsWindow::syncRuntimeState(const AppConfig& liveCfg) {
    syncRuntimeOverlayState(savedCfg_, liveCfg);
    syncRuntimeOverlayState(workingCfg_, liveCfg);
}

bool SettingsWindow::isCurrentTabLayoutCleanForQa() const {
    if (!hwnd_ || clientW_ <= sidebarW_ || bodyContentH_ <= 0.0f) return false;
    const LayoutMetrics m = computeMetrics();
    const float minX = m.cardLeft - 1.0f, maxX = m.cardLeft + m.cardW + 1.0f;
    const float maxY = kHeaderH + bodyContentH_ + 1.0f;
    for (const auto& t : targets_) {
        if (t.sticky) continue;
        if (t.rect.empty() || t.rect.width() < 56.0f || t.rect.height() < 24.0f) return false;
        if (t.rect.left < minX || t.rect.right > maxX || t.rect.top < kHeaderH || t.rect.bottom > maxY) return false;
    }
    if (activeTab_ == Tab::AiSetup && activeProvider_ == AiProvider::CloudApi) {
        auto okField = [&](const RectF& r) {
            return !r.empty() && r.width() >= 120.0f && r.height() >= ui::kControlH &&
                   r.left >= aiLay_.configCard.left && r.right <= aiLay_.configCard.right &&
                   r.top >= aiLay_.configCard.top && r.bottom <= aiLay_.configCard.bottom;
        };
        if (!okField(aiLay_.fCloudApiKey.control)) return false;
        if (cloudApiMode_ != CloudApiMode::Custom) {
            if (officialCloudModeHasTranslateOptions(cloudApiMode_) &&
                !okField(aiLay_.fGeminiTransPicker.control)) return false;
        } else {
            if (!okField(aiLay_.fCloudEndpoint.control) || !okField(aiLay_.fCloudModel.control)) return false;
            if (cloudFastPipeline_ &&
                (!okField(aiLay_.fCloudTransModel.control) || !okField(aiLay_.fCloudDecisionModel.control))) return false;
        }
    }
    return true;
}

std::wstring SettingsWindow::describeActiveTtsEngineW() const {
    if (activeProvider_ == AiProvider::CloudApi && ttsProviderIdx_ == 1) {
        return trW(uiLang_, StrId::SetTtsEngineCloud);
    }
    if ((activeProvider_ == AiProvider::BuiltinLocal ||
         (activeProvider_ == AiProvider::ExternalLocal && extTtsModeIdx_ == 1)) &&
        !selectedTtsId_.empty()) {
        if (const auto* tm = findInstalledById(selectedTtsId_)) {
            if (tm->role == ModelRole::TextToSpeech) return utf8ToWide(tm->displayName);
        }
        return utf8ToWide(selectedTtsId_);
    }
    if (activeProvider_ == AiProvider::ExternalLocal && extTtsModeIdx_ == 2) {
        const std::string md = trimAscii(workingCfg_.ai.externalTtsModel);
        if (!md.empty()) return trW(uiLang_, StrId::SetExtEngineApi) + L" \x00B7 " + utf8ToWide(md);
        return trW(uiLang_, StrId::SetExtEngineApi);
    }
    return trW(uiLang_, StrId::SetTtsEngineSystem);
}

std::string SettingsWindow::describePipelineUtf8(const AppConfig& cfg, bool isDraft) const {
    const AiProvider p = cfg.ai.effectiveProvider();
    if (p == AiProvider::Off) return trUtf8(uiLang_, StrId::SetPipeOffline);
    if (p == AiProvider::CloudApi) {
        const CloudApiMode cm = inferCloudApiMode(cfg.ai);
        if (cm != CloudApiMode::Custom) {
            std::string lbl = trUtf8(uiLang_, officialCloudModeLabelId(cm));
            if (officialCloudModeHasTranslateOptions(cm)) {
                const auto& gOpts = officialCloudTranslateOptions(cm);
                const int gi = findOfficialCloudTranslateOptionIdx(cfg, cm);
                lbl += " \xC2\xB7 " + std::string(gOpts[static_cast<size_t>(gi)].displayName);
            }
            if (trimAscii(cfg.ai.cloudApiKey).empty()) {
                lbl += " \xC2\xB7 " + std::string(trUtf8(uiLang_, StrId::SetPipeKeyNeeded));
            }
            return lbl;
        }
        std::string m = cfg.ai.cloudModel.empty() ? std::string(trUtf8(uiLang_, StrId::SetPipeNotConfigured)) : cfg.ai.cloudModel;
        if (cfg.ai.cloudFastPipeline) {
            if (!cfg.ai.cloudTranslateModel.empty() && cfg.ai.cloudTranslateModel != cfg.ai.cloudModel) {
                m += " + " + cfg.ai.cloudTranslateModel;
            }
            if (!cfg.ai.cloudDecisionModel.empty()) {
                m += " + " + cfg.ai.cloudDecisionModel;
            }
        }
        return std::string(trUtf8(uiLang_, StrId::SetProvCloudTitle)) + " \xC2\xB7 " + m;
    }
    if (p == AiProvider::ExternalLocal) {
        std::string srv = inferExternalServerLabel(cfg.ai.externalEndpoint);
        std::string m = cfg.ai.externalModel.empty() ? std::string(trUtf8(uiLang_, StrId::SetPipeNoModelSet)) : cfg.ai.externalModel;
        if (cfg.ai.effectiveIsSplit()) {
            return srv + " " + std::string(trUtf8(uiLang_, StrId::SetPipeSplitTag)) + " \xC2\xB7 " + m + " + " + cfg.ai.externalTranslateModel;
        }
        return srv + " \xC2\xB7 " + m;
    }

    std::string vmName, tmName;
    if (isDraft) {
        if (const auto* vm = findInstalledById(selectedVisionId_)) vmName = vm->displayName;
        if (const auto* tm = findInstalledById(selectedTranslateId_)) tmName = tm->displayName;
    } else {
        if (modelMgr_) {
            if (const auto* vm = findInstalledById(modelMgr_->matchActiveVisionId(cfg, installedModels_))) vmName = vm->displayName;
            if (const auto* tm = findInstalledById(modelMgr_->matchActiveTranslateId(cfg, installedModels_))) tmName = tm->displayName;
        }
        if (vmName.empty()) vmName = cfg.ai.model;
    }
    std::string bi = trUtf8(uiLang_, StrId::SetPipeBuiltinName);
    if (vmName.empty()) {
        return bi + " \xC2\xB7 " + std::string(trUtf8(uiLang_, isDraft ? StrId::SetPipeNoVisionInstalled : StrId::SetPipeNoModelInstalled));
    }
    if (!tmName.empty() && tmName != vmName) return bi + " \xC2\xB7 " + vmName + " + " + tmName;
    return bi + " \xC2\xB7 " + vmName;
}

std::string SettingsWindow::currentSelectedPipelineUtf8() const {
    return wideToUtf8(selectedPipelineSummaryW());
}

void SettingsWindow::ensureDirtyCache() const {
    if (dirtyCacheValid_) return;
    AppConfig draft = buildDraftConfig();
    cachedHasPendingAiChanges_ = computeHasPendingAiChanges(draft);
    cachedHasPendingChanges_ = computeHasPendingChanges(draft, cachedHasPendingAiChanges_);
    cachedSelectedPipelineW_ = utf8ToWide(describePipelineUtf8(draft, true));
    cachedSavedPipelineW_ = utf8ToWide(describePipelineUtf8(savedCfg_, false));
    dirtyCacheValid_ = true;
}

bool SettingsWindow::computeHasPendingAiChanges(const AppConfig& draft) const {
    if (activeProvider_ != savedCfg_.ai.effectiveProvider()) return true;
    if (activeProvider_ == AiProvider::BuiltinLocal) {
        if (deletedActiveModel_) return true;
        std::string savedVid = (!installedModels_.empty() && modelMgr_)
            ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_)
            : savedCfg_.ai.activeVisionModelId;
        std::string savedTid = (!installedModels_.empty() && modelMgr_)
            ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_)
            : savedCfg_.ai.activeTranslateModelId;
        std::string savedSid = savedCfg_.ai.activeSpeechModelId;
        if (!installedModels_.empty() && !savedSid.empty()) {
            const auto* sm = findInstalledById(savedSid);
            if (!sm || sm->role != ModelRole::SpeechRecognition) savedSid.clear();
        }
        std::string savedTtsId = savedCfg_.ai.activeTtsModelId;
        if (!installedModels_.empty() && !savedTtsId.empty()) {
            const auto* tm = findInstalledById(savedTtsId);
            if (!tm || tm->role != ModelRole::TextToSpeech) savedTtsId.clear();
        }
        return selectedVisionId_ != savedVid || selectedTranslateId_ != savedTid ||
               selectedSpeechId_ != savedSid || selectedTtsId_ != savedTtsId ||
               trimAscii(draft.ai.localTtsVoiceKokoro) != trimAscii(savedCfg_.ai.localTtsVoiceKokoro) ||
               draft.ai.localTtsSpeedKokoro != savedCfg_.ai.localTtsSpeedKokoro ||
               trimAscii(draft.ai.localTtsVoiceLfm) != trimAscii(savedCfg_.ai.localTtsVoiceLfm) ||
               draft.ai.localTtsSpeedLfm != savedCfg_.ai.localTtsSpeedLfm ||
               trimAscii(draft.ai.localTtsVoiceTinyVoca) != trimAscii(savedCfg_.ai.localTtsVoiceTinyVoca) ||
               draft.ai.localTtsSpeedTinyVoca != savedCfg_.ai.localTtsSpeedTinyVoca ||
               trimAscii(draft.ai.localTtsVoiceCustom) != trimAscii(savedCfg_.ai.localTtsVoiceCustom) ||
               draft.ai.localTtsSpeedCustom != savedCfg_.ai.localTtsSpeedCustom;
    }
    if (activeProvider_ == AiProvider::ExternalLocal) {
        std::string savedSid = savedCfg_.ai.activeSpeechModelId;
        if (!installedModels_.empty() && !savedSid.empty()) {
            const auto* sm = findInstalledById(savedSid);
            if (!sm || sm->role != ModelRole::SpeechRecognition) savedSid.clear();
        }
        std::string savedTtsId = savedCfg_.ai.activeTtsModelId;
        if (!installedModels_.empty() && !savedTtsId.empty()) {
            const auto* tm = findInstalledById(savedTtsId);
            if (!tm || tm->role != ModelRole::TextToSpeech) savedTtsId.clear();
        }
        return externalProfileDiffers(draft.ai, savedCfg_.ai) ||
               extVisionOn_ != savedCfg_.ai.externalVisionEnabled ||
               (extAsrModeIdx_ == 0 && selectedSpeechId_ != savedSid) ||
               (extTtsModeIdx_ == 1 && (selectedTtsId_ != savedTtsId ||
                   trimAscii(draft.ai.localTtsVoiceKokoro) != trimAscii(savedCfg_.ai.localTtsVoiceKokoro) ||
                   draft.ai.localTtsSpeedKokoro != savedCfg_.ai.localTtsSpeedKokoro ||
                   trimAscii(draft.ai.localTtsVoiceLfm) != trimAscii(savedCfg_.ai.localTtsVoiceLfm) ||
                   draft.ai.localTtsSpeedLfm != savedCfg_.ai.localTtsSpeedLfm ||
                   trimAscii(draft.ai.localTtsVoiceTinyVoca) != trimAscii(savedCfg_.ai.localTtsVoiceTinyVoca) ||
                   draft.ai.localTtsSpeedTinyVoca != savedCfg_.ai.localTtsSpeedTinyVoca ||
                   trimAscii(draft.ai.localTtsVoiceCustom) != trimAscii(savedCfg_.ai.localTtsVoiceCustom) ||
                   draft.ai.localTtsSpeedCustom != savedCfg_.ai.localTtsSpeedCustom));
    }
    if (activeProvider_ == AiProvider::CloudApi) {
        int savedTtsProvIdx = (toLowerAscii(savedCfg_.ttsProvider) == "cloud") ? 1 : 0;
        return cloudProfileDiffers(draft.ai, savedCfg_.ai) ||
               draft.captionUseLiveTranslate != savedCfg_.captionUseLiveTranslate ||
               cloudVisionOn_ != savedCfg_.ai.cloudVisionEnabled ||
               ttsProviderIdx_ != savedTtsProvIdx ||
               trimAscii(draft.ttsCloudModel) != trimAscii(savedCfg_.ttsCloudModel) ||
               trimAscii(draft.ttsCloudVoice) != trimAscii(savedCfg_.ttsCloudVoice);
    }
    return false;
}

bool SettingsWindow::computeHasPendingChanges(const AppConfig& d, bool pendingAi) const {
    if (pendingAi) return true;
    if (normOrDefault(d.ai.hfMirrorUrl, "https://huggingface.co") != normOrDefault(savedCfg_.ai.hfMirrorUrl, "https://huggingface.co") ||
        externalProfileDiffers(d.ai, savedCfg_.ai) ||
        cloudProfileDiffers(d.ai, savedCfg_.ai) ||
        extVisionOn_ != savedCfg_.ai.externalVisionEnabled ||
        cloudVisionOn_ != savedCfg_.ai.cloudVisionEnabled) {
        return true;
    }

    std::string savedSid = savedCfg_.ai.activeSpeechModelId;
    if (!installedModels_.empty() && !savedSid.empty()) {
        const auto* sm = findInstalledById(savedSid);
        if (!sm || sm->role != ModelRole::SpeechRecognition) savedSid.clear();
    }
    std::string savedTtsId = savedCfg_.ai.activeTtsModelId;
    if (!installedModels_.empty() && !savedTtsId.empty()) {
        const auto* tm = findInstalledById(savedTtsId);
        if (!tm || tm->role != ModelRole::TextToSpeech) savedTtsId.clear();
    }
    int savedThemeIdx = (savedCfg_.theme == "dark") ? 1 : (savedCfg_.theme == "light" ? 2 : 0);
    int savedAccentIdx = (toLowerAscii(savedCfg_.ttsAccent) == "uk") ? 1 : 0;
    int savedTtsProvIdx = (toLowerAscii(savedCfg_.ttsProvider) == "cloud") ? 1 : 0;
    return shortcutIdx_ != findShortcutIdx(savedCfg_.shortcutVks) ||
           paraEnabled_ != savedCfg_.paragraphTranslateEnabled ||
           paraDragIdx_ != findParaDragIdx(savedCfg_.paragraphDragVks) ||
           paraShortcutIdx_ != findParaShortcutIdx(savedCfg_.paragraphShortcutVks) ||
           captionShortcutIdx_ != findCaptionShortcutIdx(savedCfg_.captionShortcutVks) ||
           selectedSpeechId_ != savedSid ||
           selectedTtsId_ != savedTtsId ||
           d.holdMs != clampHoldMs(savedCfg_.holdMs) ||
           launchAtStartup_ != savedCfg_.launchAtStartup ||
           startMinimized_ != savedCfg_.startMinimized ||
           runAsAdmin_ != savedCfg_.runAsAdmin ||
           historyEnabled_ != savedCfg_.historyEnabled ||
           highlightWord_ != savedCfg_.highlightPickedWord ||
           trackpadLookupGesture_ != savedCfg_.trackpadLookupGesture ||
           themeIdx_ != savedThemeIdx ||
           capTransFontIdx_ != findCapTransFontIdx(savedCfg_.captionTransFontColor) ||
           capTransBgIdx_ != findCapTransBgIdx(savedCfg_.captionTransBgStyle) ||
           uiLangIdx_ != findUiLangIdx(savedCfg_.uiLanguage) ||
           targetLangIdx_ != findTargetLangIdx(savedCfg_.targetLanguage) ||
           d.sourceLanguages != normSourceLangs(savedCfg_.sourceLanguages) ||
           ttsAccentIdx_ != savedAccentIdx ||
           ttsProviderIdx_ != savedTtsProvIdx ||
           trimAscii(d.effectiveSystemTtsVoice()) != trimAscii(savedCfg_.effectiveSystemTtsVoice()) ||
           d.ttsSystemSpeed != savedCfg_.ttsSystemSpeed ||
           d.ttsSystemPitch != savedCfg_.ttsSystemPitch ||
           trimAscii(d.ai.localTtsVoiceKokoro) != trimAscii(savedCfg_.ai.localTtsVoiceKokoro) ||
           d.ai.localTtsSpeedKokoro != savedCfg_.ai.localTtsSpeedKokoro ||
           trimAscii(d.ai.localTtsVoiceLfm) != trimAscii(savedCfg_.ai.localTtsVoiceLfm) ||
           d.ai.localTtsSpeedLfm != savedCfg_.ai.localTtsSpeedLfm ||
           trimAscii(d.ai.localTtsVoiceTinyVoca) != trimAscii(savedCfg_.ai.localTtsVoiceTinyVoca) ||
           d.ai.localTtsSpeedTinyVoca != savedCfg_.ai.localTtsSpeedTinyVoca ||
           trimAscii(d.ai.localTtsVoiceCustom) != trimAscii(savedCfg_.ai.localTtsVoiceCustom) ||
           d.ai.localTtsSpeedCustom != savedCfg_.ai.localTtsSpeedCustom ||
           trimAscii(d.ttsCloudModel) != trimAscii(savedCfg_.ttsCloudModel) ||
           trimAscii(d.ttsCloudVoice) != trimAscii(savedCfg_.ttsCloudVoice) ||
           autoRead_ != savedCfg_.autoReadOnHover ||
           autoDismiss_ != savedCfg_.autoDismissOnLeave ||
           d.dictMatchMode != savedCfg_.dictMatchMode ||
           d.dictionaries != savedCfg_.dictionaries;
}

bool SettingsWindow::hasPendingAiChanges() const {
    ensureDirtyCache();
    return cachedHasPendingAiChanges_;
}

bool SettingsWindow::hasPendingChanges() const {
    ensureDirtyCache();
    return cachedHasPendingChanges_;
}

} // namespace hoverdict
