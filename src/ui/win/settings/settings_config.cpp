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
           trimAscii(a.externalTtsApiKey) != trimAscii(b.externalTtsApiKey);
}

bool cloudProfileDiffers(const AiConfig& a, const AiConfig& b) {
    const CloudApiMode ma = inferCloudApiMode(a);
    const CloudApiMode mb = inferCloudApiMode(b);
    if (ma != mb) return true;
    if (trimAscii(a.cloudApiKey) != trimAscii(b.cloudApiKey)) return true;
    if (ma == CloudApiMode::GeminiOfficial) {
        return toLowerAscii(trimAscii(a.cloudTranslateModel)) != toLowerAscii(trimAscii(b.cloudTranslateModel));
    }
    if (ma != CloudApiMode::Custom) return false;
    return trimAscii(a.cloudEndpoint) != trimAscii(b.cloudEndpoint) ||
           trimAscii(a.cloudModel) != trimAscii(b.cloudModel) ||
           a.cloudFastPipeline != b.cloudFastPipeline ||
           trimAscii(a.cloudTranslateModel) != trimAscii(b.cloudTranslateModel) ||
           trimAscii(a.cloudDecisionModel) != trimAscii(b.cloudDecisionModel);
}

std::string readEditOr(HWND edit, const std::string& fallback) {
    return edit ? ui::getEditTextUtf8(edit) : trimAscii(fallback);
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
    geminiTransIdx_ = findOfficialGeminiTranslateOptionIdx(cfg);
    hasSavedCustomCloudDraft_ = (cloudApiMode_ == CloudApiMode::Custom);
    if (hasSavedCustomCloudDraft_) {
        customCloudEp_ = cfg.ai.cloudEndpoint;
        customCloudModel_ = cfg.ai.cloudModel;
        customCloudFast_ = cfg.ai.cloudFastPipeline;
        customCloudTransModel_ = cfg.ai.cloudTranslateModel;
        customCloudDecisionModel_ = cfg.ai.cloudDecisionModel;
    } else {
        customCloudEp_.clear();
        customCloudModel_.clear();
        customCloudTransModel_.clear();
        customCloudDecisionModel_.clear();
        customCloudFast_ = false;
    }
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

void SettingsWindow::saveExternalEditsToConfig() {
    workingCfg_.ai.externalEndpoint = ui::getEditTextUtf8(edExtEndpoint_);
    workingCfg_.ai.externalModel = ui::getEditTextUtf8(edExtModel_);
    workingCfg_.ai.externalTranslateEndpoint = ui::getEditTextUtf8(edExtTransEp_);
    workingCfg_.ai.externalTranslateModel = ui::getEditTextUtf8(edExtTransModel_);
    workingCfg_.ai.externalApiKey = ui::getEditTextUtf8(edExtApiKey_);
    workingCfg_.ai.externalAsrMode = (extAsrModeIdx_ == 1) ? "external" : "builtin";
    workingCfg_.ai.externalAsrEndpoint = ui::getEditTextUtf8(edExtAsrEp_);
    workingCfg_.ai.externalAsrModel = ui::getEditTextUtf8(edExtAsrModel_);
    workingCfg_.ai.externalTtsMode = (extTtsModeIdx_ == 2) ? "external" : (extTtsModeIdx_ == 1 ? "builtin" : "system");
    workingCfg_.ai.externalTtsEndpoint = ui::getEditTextUtf8(edExtTtsEp_);
    workingCfg_.ai.externalTtsModel = ui::getEditTextUtf8(edExtTtsModel_);
    workingCfg_.ai.externalTtsVoice = ui::getEditTextUtf8(edExtTtsVoice_);
}

void SettingsWindow::syncCloudEditsFromConfig() {
    bool prev = suppressEditChange_;
    suppressEditChange_ = true;
    ui::setEditTextUtf8(edCloudEndpoint_, workingCfg_.ai.cloudEndpoint);
    ui::setEditTextUtf8(edCloudModel_, workingCfg_.ai.cloudModel);
    ui::setEditTextUtf8(edCloudApiKey_, workingCfg_.ai.cloudApiKey);
    ui::setEditTextUtf8(edCloudTransModel_, workingCfg_.ai.cloudTranslateModel);
    ui::setEditTextUtf8(edCloudDecisionModel_, workingCfg_.ai.cloudDecisionModel);
    updateCloudApiKeyCue();
    suppressEditChange_ = prev;
}

void SettingsWindow::saveCloudEditsToConfig() {
    workingCfg_.ai.cloudApiKey = ui::getEditTextUtf8(edCloudApiKey_);
    if (cloudApiMode_ != CloudApiMode::Custom) {
        applyOfficialCloudApiMode(workingCfg_.ai, cloudApiMode_);
        if (cloudApiMode_ == CloudApiMode::GeminiOfficial) {
            applyOfficialGeminiTranslateOption(workingCfg_, geminiTransIdx_);
        }
        cloudFastPipeline_ = workingCfg_.ai.cloudFastPipeline;
        return;
    }
    workingCfg_.ai.cloudApiMode = "custom";
    workingCfg_.ai.cloudEndpoint = ui::getEditTextUtf8(edCloudEndpoint_);
    workingCfg_.ai.cloudModel = ui::getEditTextUtf8(edCloudModel_);
    workingCfg_.ai.cloudFastPipeline = cloudFastPipeline_;
    workingCfg_.ai.cloudTranslateModel = ui::getEditTextUtf8(edCloudTransModel_);
    workingCfg_.ai.cloudDecisionModel = ui::getEditTextUtf8(edCloudDecisionModel_);
    hasSavedCustomCloudDraft_ = true;
    customCloudEp_ = workingCfg_.ai.cloudEndpoint;
    customCloudModel_ = workingCfg_.ai.cloudModel;
    customCloudFast_ = workingCfg_.ai.cloudFastPipeline;
    customCloudTransModel_ = workingCfg_.ai.cloudTranslateModel;
    customCloudDecisionModel_ = workingCfg_.ai.cloudDecisionModel;
}

void SettingsWindow::applyBuiltinSelectionToWorkingConfig() {
    ModelManager::applyLocalModelSelection(workingCfg_, findInstalledById(selectedVisionId_),
                                           findInstalledById(selectedTranslateId_));
}

AppConfig SettingsWindow::buildDraftConfig() const {
    AppConfig cfg = workingCfg_;
    cfg.ai.externalEndpoint          = readEditOr(edExtEndpoint_,   cfg.ai.externalEndpoint);
    cfg.ai.externalModel             = readEditOr(edExtModel_,      cfg.ai.externalModel);
    cfg.ai.externalTranslateEndpoint = readEditOr(edExtTransEp_,    cfg.ai.externalTranslateEndpoint);
    cfg.ai.externalTranslateModel    = readEditOr(edExtTransModel_, cfg.ai.externalTranslateModel);
    cfg.ai.externalApiKey            = readEditOr(edExtApiKey_,     cfg.ai.externalApiKey);
    cfg.ai.externalAsrMode           = (extAsrModeIdx_ == 1) ? "external" : "builtin";
    cfg.ai.externalAsrEndpoint       = readEditOr(edExtAsrEp_,      cfg.ai.externalAsrEndpoint);
    cfg.ai.externalAsrModel          = readEditOr(edExtAsrModel_,   cfg.ai.externalAsrModel);
    cfg.ai.externalTtsMode           = (extTtsModeIdx_ == 2) ? "external" : (extTtsModeIdx_ == 1 ? "builtin" : "system");
    cfg.ai.externalTtsEndpoint       = readEditOr(edExtTtsEp_,      cfg.ai.externalTtsEndpoint);
    cfg.ai.externalTtsModel          = readEditOr(edExtTtsModel_,   cfg.ai.externalTtsModel);
    cfg.ai.externalTtsVoice          = readEditOr(edExtTtsVoice_,   cfg.ai.externalTtsVoice);
    cfg.ai.cloudApiKey = readEditOr(edCloudApiKey_, cfg.ai.cloudApiKey);
    if (cloudApiMode_ != CloudApiMode::Custom) {
        applyOfficialCloudApiMode(cfg.ai, cloudApiMode_);
        if (cloudApiMode_ == CloudApiMode::GeminiOfficial) {
            applyOfficialGeminiTranslateOption(cfg, geminiTransIdx_);
        }
    } else {
        cfg.ai.cloudApiMode         = "custom";
        cfg.ai.cloudEndpoint        = readEditOr(edCloudEndpoint_,      cfg.ai.cloudEndpoint);
        cfg.ai.cloudModel           = readEditOr(edCloudModel_,         cfg.ai.cloudModel);
        cfg.ai.cloudFastPipeline    = cloudFastPipeline_;
        cfg.ai.cloudTranslateModel  = readEditOr(edCloudTransModel_,    cfg.ai.cloudTranslateModel);
        cfg.ai.cloudDecisionModel   = readEditOr(edCloudDecisionModel_, cfg.ai.cloudDecisionModel);
    }
    cfg.ai.externalVisionEnabled     = extVisionOn_;
    cfg.ai.cloudVisionEnabled        = cloudVisionOn_;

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

    int rawHold = edHoldMs_ ? std::atoi(ui::getEditTextUtf8(edHoldMs_).c_str()) : savedCfg_.holdMs;
    cfg.holdMs = clampHoldMs(rawHold);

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
    cfg.ttsCloudModel = readEditOr(edTtsCloudModel_, cfg.ttsCloudModel);
    cfg.ttsCloudVoice = readEditOr(edTtsCloudVoice_, cfg.ttsCloudVoice);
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
    if (edExtEndpoint_) saveExternalEditsToConfig();
    if (edCloudEndpoint_) saveCloudEditsToConfig();
    return buildDraftConfig();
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
        const std::string md = trimAscii(readEditOr(edExtTtsModel_, workingCfg_.ai.externalTtsModel));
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
        if (cm == CloudApiMode::GeminiOfficial || cm == CloudApiMode::OpenAiOfficial) {
            std::string lbl = trUtf8(uiLang_, cm == CloudApiMode::GeminiOfficial
                ? StrId::SetCloudModeGemini : StrId::SetCloudModeOpenAi);
            if (cm == CloudApiMode::GeminiOfficial) {
                const auto& gOpts = officialGeminiTranslateOptions();
                const int gi = findOfficialGeminiTranslateOptionIdx(cfg);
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
               selectedSpeechId_ != savedSid || selectedTtsId_ != savedTtsId;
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
               (extTtsModeIdx_ == 1 && selectedTtsId_ != savedTtsId);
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
