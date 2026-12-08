#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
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

std::string normFlashAttn(const std::string& s) {
    std::string f = toLowerAscii(trimAscii(s));
    return (f == "on" || f == "off") ? f : std::string("auto");
}

int clampHoldMs(int raw) {
    return std::max(50, std::min(2000, raw > 0 ? raw : 200));
}

int findShortcutIdx(const std::vector<int>& vks) {
    const auto& presets = shortcutPresets();
    for (size_t i = 0; i < presets.size(); ++i) {
        if (presets[i].vks == vks) return static_cast<int>(i);
    }
    return 0;
}

int findParaDragIdx(const std::vector<int>& vks) {
    const auto& presets = paraDragPresets();
    for (size_t i = 0; i < presets.size(); ++i) {
        if (presets[i].vks == vks) return static_cast<int>(i);
    }
    return vks.empty() ? static_cast<int>(presets.size()) - 1 : 0;
}

int findParaShortcutIdx(const std::vector<int>& vks) {
    const auto& presets = paraShortcutPresets();
    for (size_t i = 0; i < presets.size(); ++i) {
        if (presets[i].vks == vks) return static_cast<int>(i);
    }
    return vks.empty() ? static_cast<int>(presets.size()) - 1 : 0;
}

int findUiLangIdx(const std::string& code) {
    const auto& uiLangs = uiLanguagePresets();
    std::string low = toLowerAscii(code);
    for (size_t i = 0; i < uiLangs.size(); ++i) {
        if (toLowerAscii(uiLangs[i].code) == low) return static_cast<int>(i);
    }
    return 0;
}

int findTargetLangIdx(const std::string& val) {
    const auto& langs = targetLangPresets();
    std::string low = toLowerAscii(val);
    for (size_t i = 0; i < langs.size(); ++i) {
        if (toLowerAscii(langs[i].value) == low) return static_cast<int>(i);
    }
    return 0;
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

bool managedLlamaDiffers(const ManagedLlamaConfig& a, const ManagedLlamaConfig& b) {
    return accelIdxToMode(accelModeToIdx(a.accelMode)) != accelIdxToMode(accelModeToIdx(b.accelMode)) ||
           a.gpuLayers != b.gpuLayers || a.ctxSize != b.ctxSize ||
           a.port != b.port || a.translatePort != b.translatePort ||
           trimAscii(a.accelDevice) != trimAscii(b.accelDevice) ||
           normFlashAttn(a.flashAttn) != normFlashAttn(b.flashAttn) ||
           a.cpuThreads != b.cpuThreads ||
           normOrDefault(a.serverExe, "runtime/llama-server.exe") != normOrDefault(b.serverExe, "runtime/llama-server.exe");
}

bool externalProfileDiffers(const AiConfig& a, const AiConfig& b) {
    return normOrDefault(a.externalEndpoint, "http://127.0.0.1:11434/v1/chat/completions") !=
               normOrDefault(b.externalEndpoint, "http://127.0.0.1:11434/v1/chat/completions") ||
           trimAscii(a.externalModel) != trimAscii(b.externalModel) ||
           trimAscii(a.externalTranslateEndpoint) != trimAscii(b.externalTranslateEndpoint) ||
           trimAscii(a.externalTranslateModel) != trimAscii(b.externalTranslateModel) ||
           trimAscii(a.externalApiKey) != trimAscii(b.externalApiKey);
}

bool cloudProfileDiffers(const AiConfig& a, const AiConfig& b) {
    return trimAscii(a.cloudEndpoint) != trimAscii(b.cloudEndpoint) ||
           trimAscii(a.cloudModel) != trimAscii(b.cloudModel) ||
           trimAscii(a.cloudApiKey) != trimAscii(b.cloudApiKey);
}

std::string readEditOr(HWND edit, const std::string& fallback) {
    return edit ? ui::getEditTextUtf8(edit) : trimAscii(fallback);
}

} // namespace

void SettingsWindow::refreshInstalledModels() {
    if (!modelMgr_) return;
    installedModels_ = modelMgr_->scanInstalledModels();
    totalStorageBytes_ = modelMgr_->totalManagedStorageBytes(installedModels_);

    freeDiskBytes_ = 0;
    ULARGE_INTEGER avail{};
    std::wstring dir = modelMgr_->modelsDir();
    if ((!dir.empty() && GetDiskFreeSpaceExW(dir.c_str(), &avail, nullptr, nullptr)) ||
        GetDiskFreeSpaceExW(utf8ToWide(getExeDirUtf8()).c_str(), &avail, nullptr, nullptr)) {
        freeDiskBytes_ = avail.QuadPart;
    }

    if (!selectedVisionId_.empty() && !findInstalledById(selectedVisionId_)) selectedVisionId_.clear();
    if (!selectedTranslateId_.empty() && !findInstalledById(selectedTranslateId_)) selectedTranslateId_.clear();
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
    dicts_.push_back({ norm, ui::getFileSize64Utf8(norm) });
    if (selectedDictIdx_ < 0) selectedDictIdx_ = 0;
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

    refreshInstalledModels();

    shortcutIdx_ = findShortcutIdx(cfg.shortcutVks);
    paraEnabled_ = cfg.paragraphTranslateEnabled;
    paraDragIdx_ = findParaDragIdx(cfg.paragraphDragVks);
    paraShortcutIdx_ = findParaShortcutIdx(cfg.paragraphShortcutVks);
    ui::setEditTextUtf8(edHoldMs_, std::to_string(cfg.holdMs));
    prefetchOn_ = cfg.shouldPrefetchOnPress();
    launchAtStartup_ = cfg.launchAtStartup;
    startMinimized_ = cfg.startMinimized;
    themeIdx_ = (cfg.theme == "dark") ? 1 : (cfg.theme == "light" ? 2 : 0);
    autoRead_ = cfg.autoReadOnHover;
    autoDismiss_ = cfg.autoDismissOnLeave;
    ttsAccentIdx_ = (toLowerAscii(cfg.ttsAccent) == "uk") ? 1 : 0;

    targetLangIdx_ = findTargetLangIdx(cfg.targetLanguage);
    uiLangIdx_ = findUiLangIdx(cfg.uiLanguage);
    uiLang_ = resolveUiLanguage(cfg.uiLanguage);
    surface_.setUiLanguage(uiLang_);
    updateEditCueBanners();

    sourceLanguages_ = normSourceLangs(cfg.sourceLanguages);
    dicts_.clear();
    dicts_.reserve(cfg.dictionaries.size());
    for (const auto& p : cfg.dictionaries) dicts_.push_back({ p, ui::getFileSize64Utf8(p) });
    selectedDictIdx_ = dicts_.empty() ? -1 : 0;

    activeProvider_ = cfg.ai.effectiveProvider();
    accelIdx_ = accelModeToIdx(cfg.ai.managedLlama.accelMode);

    selectedVisionId_ = modelMgr_ ? modelMgr_->matchActiveVisionId(cfg, installedModels_) : cfg.ai.activeVisionModelId;
    selectedTranslateId_ = modelMgr_ ? modelMgr_->matchActiveTranslateId(cfg, installedModels_) : cfg.ai.activeTranslateModelId;
    if (selectedVisionId_.empty()) {
        for (const auto& m : installedModels_) {
            if (m.hasVision()) { selectedVisionId_ = m.id; break; }
        }
    }

    syncExternalEditsFromConfig();
    syncCloudEditsFromConfig();
    suppressEditChange_ = prevSuppress;
}

void SettingsWindow::syncExternalEditsFromConfig() {
    bool prev = suppressEditChange_;
    suppressEditChange_ = true;
    ui::setEditTextUtf8(edExtEndpoint_, normOrDefault(workingCfg_.ai.externalEndpoint, "http://127.0.0.1:11434/v1/chat/completions"));
    ui::setEditTextUtf8(edExtModel_, workingCfg_.ai.externalModel);
    ui::setEditTextUtf8(edExtTransEp_, workingCfg_.ai.externalTranslateEndpoint);
    ui::setEditTextUtf8(edExtTransModel_, workingCfg_.ai.externalTranslateModel);
    ui::setEditTextUtf8(edExtApiKey_, workingCfg_.ai.externalApiKey);
    suppressEditChange_ = prev;
}

void SettingsWindow::saveExternalEditsToConfig() {
    workingCfg_.ai.externalEndpoint = ui::getEditTextUtf8(edExtEndpoint_);
    workingCfg_.ai.externalModel = ui::getEditTextUtf8(edExtModel_);
    workingCfg_.ai.externalTranslateEndpoint = ui::getEditTextUtf8(edExtTransEp_);
    workingCfg_.ai.externalTranslateModel = ui::getEditTextUtf8(edExtTransModel_);
    workingCfg_.ai.externalApiKey = ui::getEditTextUtf8(edExtApiKey_);
}

void SettingsWindow::syncCloudEditsFromConfig() {
    bool prev = suppressEditChange_;
    suppressEditChange_ = true;
    ui::setEditTextUtf8(edCloudEndpoint_, workingCfg_.ai.cloudEndpoint);
    ui::setEditTextUtf8(edCloudModel_, workingCfg_.ai.cloudModel);
    ui::setEditTextUtf8(edCloudApiKey_, workingCfg_.ai.cloudApiKey);
    suppressEditChange_ = prev;
}

void SettingsWindow::saveCloudEditsToConfig() {
    workingCfg_.ai.cloudEndpoint = ui::getEditTextUtf8(edCloudEndpoint_);
    workingCfg_.ai.cloudModel = ui::getEditTextUtf8(edCloudModel_);
    workingCfg_.ai.cloudApiKey = ui::getEditTextUtf8(edCloudApiKey_);
}

void SettingsWindow::applyBuiltinSelectionToWorkingConfig() {
    bool keepVisionPref = workingCfg_.ai.visionEnabled;
    ModelManager::applyLocalModelSelection(workingCfg_, findInstalledById(selectedVisionId_),
                                           findInstalledById(selectedTranslateId_));
    if (!keepVisionPref) workingCfg_.ai.visionEnabled = false;
    workingCfg_.ai.managedLlama.accelMode = accelIdxToMode(accelIdx_);
}

AppConfig SettingsWindow::buildDraftConfig() const {
    AppConfig cfg = workingCfg_;
    cfg.ai.externalEndpoint          = readEditOr(edExtEndpoint_,   cfg.ai.externalEndpoint);
    cfg.ai.externalModel             = readEditOr(edExtModel_,      cfg.ai.externalModel);
    cfg.ai.externalTranslateEndpoint = readEditOr(edExtTransEp_,    cfg.ai.externalTranslateEndpoint);
    cfg.ai.externalTranslateModel    = readEditOr(edExtTransModel_, cfg.ai.externalTranslateModel);
    cfg.ai.externalApiKey            = readEditOr(edExtApiKey_,     cfg.ai.externalApiKey);
    cfg.ai.cloudEndpoint             = readEditOr(edCloudEndpoint_, cfg.ai.cloudEndpoint);
    cfg.ai.cloudModel                = readEditOr(edCloudModel_,    cfg.ai.cloudModel);
    cfg.ai.cloudApiKey               = readEditOr(edCloudApiKey_,   cfg.ai.cloudApiKey);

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

    int rawHold = edHoldMs_ ? std::atoi(ui::getEditTextUtf8(edHoldMs_).c_str()) : savedCfg_.holdMs;
    cfg.holdMs = clampHoldMs(rawHold);

    bool autoDef = (cfg.shortcutVks.size() >= 2);
    cfg.prefetchMode = (prefetchOn_ == autoDef) ? "auto" : (prefetchOn_ ? "on" : "off");
    cfg.theme = (themeIdx_ == 1) ? "dark" : (themeIdx_ == 2 ? "light" : "auto");

    const auto& uiLangs = uiLanguagePresets();
    if (uiLangIdx_ >= 0 && uiLangIdx_ < static_cast<int>(uiLangs.size())) cfg.uiLanguage = uiLangs[uiLangIdx_].code;
    cfg.sourceLanguages = sourceLanguages_.empty() ? std::vector<std::string>{ "en" } : sourceLanguages_;

    const auto& langs = targetLangPresets();
    if (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size())) cfg.targetLanguage = langs[targetLangIdx_].value;

    cfg.ttsAccent = (ttsAccentIdx_ == 1) ? "uk" : "us";
    cfg.launchAtStartup = launchAtStartup_;
    cfg.startMinimized = startMinimized_;
    cfg.autoReadOnHover = autoRead_;
    cfg.autoDismissOnLeave = autoDismiss_;
    cfg.dictionaries = dictPaths();

    cfg.ai.managedLlama.accelMode = accelIdxToMode(accelIdx_);
    cfg.ai.provider = aiProviderToString(activeProvider_);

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
        bool isSplit = !cfg.ai.externalTranslateModel.empty() && cfg.ai.externalTranslateModel != cfg.ai.externalModel;
        cfg.ai.mode = isSplit ? "local_split" : "local_vlm";
        cfg.ai.endpoint = cfg.ai.externalEndpoint;
        cfg.ai.model = cfg.ai.externalModel;
        cfg.ai.apiKey = cfg.ai.externalApiKey;
        cfg.ai.translateEndpoint = cfg.ai.externalTranslateEndpoint.empty() ? cfg.ai.externalEndpoint : cfg.ai.externalTranslateEndpoint;
        cfg.ai.translateModel = isSplit ? cfg.ai.externalTranslateModel : cfg.ai.externalModel;
        cfg.ai.translateApiKey = cfg.ai.externalTranslateApiKey.empty() ? cfg.ai.externalApiKey : cfg.ai.externalTranslateApiKey;
    } else {
        bool keepVisionPref = cfg.ai.visionEnabled;
        ModelManager::applyLocalModelSelection(cfg, findInstalledById(selectedVisionId_),
                                               findInstalledById(selectedTranslateId_));
        if (!keepVisionPref) cfg.ai.visionEnabled = false;
        cfg.ai.managedLlama.accelMode = accelIdxToMode(accelIdx_);
    }
    return cfg;
}

AppConfig SettingsWindow::buildFinalConfig() {
    if (edExtEndpoint_) saveExternalEditsToConfig();
    if (edCloudEndpoint_) saveCloudEditsToConfig();
    return buildDraftConfig();
}

std::string SettingsWindow::describePipelineUtf8(const AppConfig& cfg, bool isDraft) const {
    const AiProvider p = cfg.ai.effectiveProvider();
    if (p == AiProvider::Off) return trUtf8(uiLang_, StrId::SetPipeOffline);
    if (p == AiProvider::CloudApi) {
        std::string m = cfg.ai.cloudModel.empty() ? std::string(trUtf8(uiLang_, StrId::SetPipeNotConfigured)) : cfg.ai.cloudModel;
        return std::string(trUtf8(uiLang_, StrId::SetProvCloudTitle)) + " \xC2\xB7 " + m;
    }
    if (p == AiProvider::ExternalLocal) {
        std::string srv = inferExternalServerLabel(cfg.ai.externalEndpoint);
        std::string m = cfg.ai.externalModel.empty() ? std::string(trUtf8(uiLang_, StrId::SetPipeNoModelSet)) : cfg.ai.externalModel;
        if (!cfg.ai.externalTranslateModel.empty() && cfg.ai.externalTranslateModel != cfg.ai.externalModel) {
            return srv + " " + std::string(trUtf8(uiLang_, StrId::SetPipeSplitTag)) + " \xC2\xB7 " + m + " + " + cfg.ai.externalTranslateModel;
        }
        return srv + " \xC2\xB7 " + m;
    }

    std::string acc = wideToUtf8(accelDisplayTagLocalized(uiLang_, cfg.ai.managedLlama.accelMode));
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
    if (!tmName.empty() && tmName != vmName) return bi + " \xC2\xB7 " + vmName + " + " + tmName + " (" + acc + ")";
    return bi + " \xC2\xB7 " + vmName + " (" + acc + ")";
}

std::string SettingsWindow::currentSelectedPipelineUtf8() const {
    return describePipelineUtf8(buildDraftConfig(), true);
}

bool SettingsWindow::hasPendingAiChanges() const {
    if (activeProvider_ != savedCfg_.ai.effectiveProvider()) return true;
    AppConfig draft = buildDraftConfig();
    if (activeProvider_ == AiProvider::BuiltinLocal) {
        if (deletedActiveModel_) return true;
        std::string savedVid = modelMgr_ ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_) : savedCfg_.ai.activeVisionModelId;
        std::string savedTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_) : savedCfg_.ai.activeTranslateModelId;
        return selectedVisionId_ != savedVid || selectedTranslateId_ != savedTid ||
               managedLlamaDiffers(draft.ai.managedLlama, savedCfg_.ai.managedLlama) ||
               draft.ai.visionEnabled != savedCfg_.ai.visionEnabled;
    }
    if (activeProvider_ == AiProvider::ExternalLocal) {
        return externalProfileDiffers(draft.ai, savedCfg_.ai) ||
               draft.ai.externalVisionEnabled != savedCfg_.ai.externalVisionEnabled;
    }
    if (activeProvider_ == AiProvider::CloudApi) {
        return cloudProfileDiffers(draft.ai, savedCfg_.ai) ||
               draft.ai.cloudVisionEnabled != savedCfg_.ai.cloudVisionEnabled;
    }
    return false;
}

bool SettingsWindow::hasPendingChanges() const {
    if (hasPendingAiChanges()) return true;
    AppConfig d = buildDraftConfig();
    if (d.ai.timeoutMs != savedCfg_.ai.timeoutMs ||
        normOrDefault(d.ai.hfMirrorUrl, "https://huggingface.co") != normOrDefault(savedCfg_.ai.hfMirrorUrl, "https://huggingface.co") ||
        trimAscii(d.ai.hfToken) != trimAscii(savedCfg_.ai.hfToken) ||
        managedLlamaDiffers(d.ai.managedLlama, savedCfg_.ai.managedLlama) ||
        externalProfileDiffers(d.ai, savedCfg_.ai) ||
        cloudProfileDiffers(d.ai, savedCfg_.ai) ||
        d.ai.visionEnabled != savedCfg_.ai.visionEnabled ||
        d.ai.externalVisionEnabled != savedCfg_.ai.externalVisionEnabled ||
        d.ai.cloudVisionEnabled != savedCfg_.ai.cloudVisionEnabled) {
        return true;
    }

    int savedThemeIdx = (savedCfg_.theme == "dark") ? 1 : (savedCfg_.theme == "light" ? 2 : 0);
    int savedAccentIdx = (toLowerAscii(savedCfg_.ttsAccent) == "uk") ? 1 : 0;
    return shortcutIdx_ != findShortcutIdx(savedCfg_.shortcutVks) ||
           paraEnabled_ != savedCfg_.paragraphTranslateEnabled ||
           paraDragIdx_ != findParaDragIdx(savedCfg_.paragraphDragVks) ||
           paraShortcutIdx_ != findParaShortcutIdx(savedCfg_.paragraphShortcutVks) ||
           d.holdMs != clampHoldMs(savedCfg_.holdMs) ||
           prefetchOn_ != savedCfg_.shouldPrefetchOnPress() ||
           launchAtStartup_ != savedCfg_.launchAtStartup ||
           startMinimized_ != savedCfg_.startMinimized ||
           themeIdx_ != savedThemeIdx ||
           uiLangIdx_ != findUiLangIdx(savedCfg_.uiLanguage) ||
           targetLangIdx_ != findTargetLangIdx(savedCfg_.targetLanguage) ||
           d.sourceLanguages != normSourceLangs(savedCfg_.sourceLanguages) ||
           ttsAccentIdx_ != savedAccentIdx ||
           autoRead_ != savedCfg_.autoReadOnHover ||
           autoDismiss_ != savedCfg_.autoDismissOnLeave ||
           d.dictionaries != savedCfg_.dictionaries;
}

} // namespace hoverdict
