#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "ai/ai_client.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstdlib>
#include <thread>

namespace hoverdict {

using namespace settings_ui;

namespace {

std::string normServerExe(const std::string& s) {
    std::string t = trimAscii(s);
    return t.empty() ? std::string("runtime/llama-server.exe") : t;
}

std::string normExtEndpoint(const std::string& s) {
    std::string t = trimAscii(s);
    return t.empty() ? std::string("http://127.0.0.1:11434/v1/chat/completions") : t;
}

std::string normHfMirror(const std::string& s) {
    std::string t = trimAscii(s);
    return t.empty() ? std::string("https://huggingface.co") : t;
}

std::string normFlashAttn(const std::string& s) {
    std::string f = toLowerAscii(trimAscii(s));
    return (f == "on" || f == "off") ? f : std::string("auto");
}

} // namespace

void SettingsWindow::refreshInstalledModels() {
    if (!modelMgr_) return;
    installedModels_ = modelMgr_->scanInstalledModels();
    totalStorageBytes_ = modelMgr_->totalManagedStorageBytes(installedModels_);

    freeDiskBytes_ = 0;
    std::wstring dir = modelMgr_->modelsDir();
    ULARGE_INTEGER avail{};
    if (!dir.empty() && GetDiskFreeSpaceExW(dir.c_str(), &avail, nullptr, nullptr)) {
        freeDiskBytes_ = avail.QuadPart;
    } else {
        std::wstring exeDir = utf8ToWide(getExeDirUtf8());
        if (!exeDir.empty() && GetDiskFreeSpaceExW(exeDir.c_str(), &avail, nullptr, nullptr)) {
            freeDiskBytes_ = avail.QuadPart;
        }
    }

    if (!selectedVisionId_.empty() && !findInstalledById(selectedVisionId_)) {
        selectedVisionId_.clear();
    }
    if (!selectedTranslateId_.empty() && !findInstalledById(selectedTranslateId_)) {
        selectedTranslateId_.clear();
    }
}

const InstalledModel* SettingsWindow::findInstalledById(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const auto& m : installedModels_) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

void SettingsWindow::refreshDictFileSizes() {
    dictFileSizes_.resize(dictList_.size(), 0);
    for (size_t i = 0; i < dictList_.size(); ++i) {
        dictFileSizes_[i] = ui::getFileSize64Utf8(dictList_[i]);
    }
}

void SettingsWindow::startAsyncModelDelete(const InstalledModel& model, bool deleteFilesOnDisk) {
    if (!modelMgr_) return;
    if (deleteBusy_.exchange(true, std::memory_order_acq_rel)) return;
    if (deleteThread_.joinable()) {
        deleteThread_.join();
    }
    footerNotice_ = trFmtW(uiLang_, StrId::SetFooterRemovingFmt, utf8ToWide(model.displayName));
    footerNoticeKind_ = 1;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);

    auto mb = mailbox_;
    ModelManager* mgr = modelMgr_;
    auto beforeDel = onBeforeDelete_;
    deleteThread_ = std::thread([this, mb, mgr, beforeDel, model, deleteFilesOnDisk]() {
        if (beforeDel) beforeDel(model);
        uint64_t freed = 0;
        std::string err;
        bool ok = mgr->deleteModel(model.id, deleteFilesOnDisk, &freed, err);
        deleteBusy_.store(false, std::memory_order_release);
        if (!mb || mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::DeleteDone;
        m.ok = ok;
        m.text = err;
        m.deletedModelId = model.id;
        m.deletedDisplayName = model.displayName;
        m.freedBytes = freed;
        m.deletedFilesOnDisk = deleteFilesOnDisk;
        {
            std::lock_guard<std::mutex> lock(mb->mu);
            mb->items.push_back(std::move(m));
        }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    });
}

void SettingsWindow::populateFromConfig(const AppConfig& cfg) {
    bool prevSuppress = suppressEditChange_;
    suppressEditChange_ = true;

    refreshInstalledModels();

    shortcutIdx_ = 0;
    const auto& presets = shortcutPresets();
    for (size_t i = 0; i < presets.size(); ++i) {
        if (presets[i].vks == cfg.shortcutVks) { shortcutIdx_ = static_cast<int>(i); break; }
    }
    ui::setEditTextUtf8(edHoldMs_, std::to_string(cfg.holdMs));
    prefetchOn_ = cfg.shouldPrefetchOnPress();
    launchAtStartup_ = cfg.launchAtStartup;
    startMinimized_ = cfg.startMinimized;
    themeIdx_ = (cfg.theme == "dark") ? 1 : (cfg.theme == "light" ? 2 : 0);
    autoRead_ = cfg.autoReadOnHover;
    autoDismiss_ = cfg.autoDismissOnLeave;
    ttsAccentIdx_ = (toLowerAscii(cfg.ttsAccent) == "uk") ? 1 : 0;

    targetLangIdx_ = 0;
    const auto& langs = targetLangPresets();
    for (size_t i = 0; i < langs.size(); ++i) {
        if (toLowerAscii(langs[i].value) == toLowerAscii(cfg.targetLanguage)) {
            targetLangIdx_ = static_cast<int>(i);
            break;
        }
    }

    uiLangIdx_ = 0;
    const auto& uiLangs = uiLanguagePresets();
    for (size_t i = 0; i < uiLangs.size(); ++i) {
        if (toLowerAscii(uiLangs[i].code) == toLowerAscii(cfg.uiLanguage)) {
            uiLangIdx_ = static_cast<int>(i);
            break;
        }
    }
    uiLang_ = resolveUiLanguage(cfg.uiLanguage);
    surface_.setUiLanguage(uiLang_);
    updateEditCueBanners();

    sourceLanguages_.clear();
    for (const auto& s : cfg.sourceLanguages) {
        std::string norm = normalizeSourceLanguageCode(s);
        if (!norm.empty() && std::find(sourceLanguages_.begin(), sourceLanguages_.end(), norm) == sourceLanguages_.end()) {
            sourceLanguages_.push_back(norm);
        }
    }
    if (sourceLanguages_.empty()) sourceLanguages_.push_back("en");

    dictList_ = cfg.dictionaries;
    refreshDictFileSizes();
    selectedDictIdx_ = dictList_.empty() ? -1 : 0;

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
    bool prevSuppress = suppressEditChange_;
    suppressEditChange_ = true;
    ui::setEditTextUtf8(edExtEndpoint_, workingCfg_.ai.externalEndpoint.empty()
                                            ? "http://127.0.0.1:11434/v1/chat/completions"
                                            : workingCfg_.ai.externalEndpoint);
    ui::setEditTextUtf8(edExtModel_, workingCfg_.ai.externalModel);
    ui::setEditTextUtf8(edExtTransEp_, workingCfg_.ai.externalTranslateEndpoint);
    ui::setEditTextUtf8(edExtTransModel_, workingCfg_.ai.externalTranslateModel);
    ui::setEditTextUtf8(edExtApiKey_, workingCfg_.ai.externalApiKey);
    suppressEditChange_ = prevSuppress;
}

void SettingsWindow::saveExternalEditsToConfig() {
    workingCfg_.ai.externalEndpoint = ui::getEditTextUtf8(edExtEndpoint_);
    workingCfg_.ai.externalModel = ui::getEditTextUtf8(edExtModel_);
    workingCfg_.ai.externalTranslateEndpoint = ui::getEditTextUtf8(edExtTransEp_);
    workingCfg_.ai.externalTranslateModel = ui::getEditTextUtf8(edExtTransModel_);
    workingCfg_.ai.externalApiKey = ui::getEditTextUtf8(edExtApiKey_);
}

void SettingsWindow::syncCloudEditsFromConfig() {
    bool prevSuppress = suppressEditChange_;
    suppressEditChange_ = true;
    ui::setEditTextUtf8(edCloudEndpoint_, workingCfg_.ai.cloudEndpoint);
    ui::setEditTextUtf8(edCloudModel_, workingCfg_.ai.cloudModel);
    ui::setEditTextUtf8(edCloudApiKey_, workingCfg_.ai.cloudApiKey);
    suppressEditChange_ = prevSuppress;
}

void SettingsWindow::saveCloudEditsToConfig() {
    workingCfg_.ai.cloudEndpoint = ui::getEditTextUtf8(edCloudEndpoint_);
    workingCfg_.ai.cloudModel = ui::getEditTextUtf8(edCloudModel_);
    workingCfg_.ai.cloudApiKey = ui::getEditTextUtf8(edCloudApiKey_);
}

void SettingsWindow::applyBuiltinSelectionToWorkingConfig() {
    const InstalledModel* vm = findInstalledById(selectedVisionId_);
    const InstalledModel* tm = findInstalledById(selectedTranslateId_);
    bool keepVisionPref = workingCfg_.ai.visionEnabled;
    ModelManager::applyLocalModelSelection(workingCfg_, vm, tm);
    if (!keepVisionPref) workingCfg_.ai.visionEnabled = false;
    workingCfg_.ai.managedLlama.accelMode = accelIdxToMode(accelIdx_);
}

AppConfig SettingsWindow::buildFinalConfig() {
    if (edExtEndpoint_) saveExternalEditsToConfig();
    if (edCloudEndpoint_) saveCloudEditsToConfig();

    AppConfig cfg = workingCfg_;
    const auto& presets = shortcutPresets();
    if (shortcutIdx_ >= 0 && shortcutIdx_ < static_cast<int>(presets.size())) {
        cfg.shortcutVks = presets[shortcutIdx_].vks;
    }

    int hold = std::atoi(ui::getEditTextUtf8(edHoldMs_).c_str());
    cfg.holdMs = std::max(50, std::min(2000, hold > 0 ? hold : 200));

    bool autoDef = (cfg.shortcutVks.size() >= 2);
    if (prefetchOn_ == autoDef) cfg.prefetchMode = "auto";
    else cfg.prefetchMode = prefetchOn_ ? "on" : "off";

    cfg.theme = (themeIdx_ == 1) ? "dark" : (themeIdx_ == 2 ? "light" : "auto");
    const auto& uiLangs = uiLanguagePresets();
    if (uiLangIdx_ >= 0 && uiLangIdx_ < static_cast<int>(uiLangs.size())) {
        cfg.uiLanguage = uiLangs[uiLangIdx_].code;
    }
    cfg.sourceLanguages = sourceLanguages_.empty() ? std::vector<std::string>{ "en" } : sourceLanguages_;
    const auto& langs = targetLangPresets();
    if (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size())) {
        cfg.targetLanguage = langs[targetLangIdx_].value;
    }
    cfg.ttsAccent = (ttsAccentIdx_ == 1) ? "uk" : "us";
    cfg.launchAtStartup = launchAtStartup_;
    cfg.startMinimized = startMinimized_;
    cfg.autoReadOnHover = autoRead_;
    cfg.autoDismissOnLeave = autoDismiss_;
    cfg.dictionaries = dictList_;

    cfg.ai.managedLlama.accelMode = accelIdxToMode(accelIdx_);
    cfg.ai.provider = aiProviderToString(activeProvider_);

    if (activeProvider_ == AiProvider::Off) {
        cfg.ai.enabled = false;
        cfg.ai.mode = "off";
        cfg.ai.managedLlama.autoStart = false;
        cfg.ai.managedLlama.translateAutoStart = false;
    } else if (activeProvider_ == AiProvider::CloudApi) {
        cfg.ai.enabled = true;
        cfg.ai.mode = "openai_api";
        cfg.ai.managedLlama.autoStart = false;
        cfg.ai.managedLlama.translateAutoStart = false;
    } else if (activeProvider_ == AiProvider::ExternalLocal) {
        cfg.ai.enabled = true;
        cfg.ai.managedLlama.autoStart = false;
        cfg.ai.managedLlama.translateAutoStart = false;
        bool isSplit = !cfg.ai.externalTranslateModel.empty() &&
                       cfg.ai.externalTranslateModel != cfg.ai.externalModel;
        cfg.ai.mode = isSplit ? "local_split" : "local_vlm";
        cfg.ai.endpoint = cfg.ai.externalEndpoint;
        cfg.ai.model = cfg.ai.externalModel;
        cfg.ai.apiKey = cfg.ai.externalApiKey;
        cfg.ai.translateEndpoint = cfg.ai.externalTranslateEndpoint.empty()
            ? cfg.ai.externalEndpoint : cfg.ai.externalTranslateEndpoint;
        cfg.ai.translateModel = isSplit ? cfg.ai.externalTranslateModel : cfg.ai.externalModel;
        cfg.ai.translateApiKey = cfg.ai.externalTranslateApiKey.empty()
            ? cfg.ai.externalApiKey : cfg.ai.externalTranslateApiKey;
    } else {
        const InstalledModel* vm = findInstalledById(selectedVisionId_);
        const InstalledModel* tm = findInstalledById(selectedTranslateId_);
        bool keepVisionPref = cfg.ai.visionEnabled;
        ModelManager::applyLocalModelSelection(cfg, vm, tm);
        if (!keepVisionPref) cfg.ai.visionEnabled = false;
        cfg.ai.managedLlama.accelMode = accelIdxToMode(accelIdx_);
    }

    return cfg;
}

std::string SettingsWindow::describePipelineUtf8(const AppConfig& cfg) const {
    const AiProvider p = cfg.ai.effectiveProvider();
    if (p == AiProvider::Off) {
        return trUtf8(uiLang_, StrId::SetPipeOffline);
    }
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
    std::string vmName;
    std::string tmName;
    if (modelMgr_) {
        std::string vid = modelMgr_->matchActiveVisionId(cfg, installedModels_);
        std::string tid = modelMgr_->matchActiveTranslateId(cfg, installedModels_);
        if (const auto* vm = findInstalledById(vid)) vmName = vm->displayName;
        if (const auto* tm = findInstalledById(tid)) tmName = tm->displayName;
    }
    if (vmName.empty()) vmName = cfg.ai.model;
    std::string bi = trUtf8(uiLang_, StrId::SetPipeBuiltinName);
    if (vmName.empty()) return bi + " \xC2\xB7 " + std::string(trUtf8(uiLang_, StrId::SetPipeNoModelInstalled));
    if (!tmName.empty() && tmName != vmName) {
        return bi + " \xC2\xB7 " + vmName + " + " + tmName + " (" + acc + ")";
    }
    return bi + " \xC2\xB7 " + vmName + " (" + acc + ")";
}

std::string SettingsWindow::currentSelectedPipelineUtf8() const {
    if (activeProvider_ == AiProvider::Off) {
        return trUtf8(uiLang_, StrId::SetPipeOffline);
    }
    if (activeProvider_ == AiProvider::CloudApi) {
        std::string m = edCloudModel_ ? ui::getEditTextUtf8(edCloudModel_) : workingCfg_.ai.cloudModel;
        return std::string(trUtf8(uiLang_, StrId::SetProvCloudTitle)) + " \xC2\xB7 " +
               (m.empty() ? std::string(trUtf8(uiLang_, StrId::SetPipeNotConfigured)) : m);
    }
    if (activeProvider_ == AiProvider::ExternalLocal) {
        std::string ep = edExtEndpoint_ ? ui::getEditTextUtf8(edExtEndpoint_) : workingCfg_.ai.externalEndpoint;
        std::string m = edExtModel_ ? ui::getEditTextUtf8(edExtModel_) : workingCfg_.ai.externalModel;
        std::string tm = edExtTransModel_ ? ui::getEditTextUtf8(edExtTransModel_) : workingCfg_.ai.externalTranslateModel;
        std::string srv = inferExternalServerLabel(ep);
        if (m.empty()) m = trUtf8(uiLang_, StrId::SetPipeNoModelSet);
        if (!tm.empty() && tm != m) return srv + " " + std::string(trUtf8(uiLang_, StrId::SetPipeSplitTag)) + " \xC2\xB7 " + m + " + " + tm;
        return srv + " \xC2\xB7 " + m;
    }
    std::string acc = wideToUtf8(accelDisplayTagLocalized(uiLang_, accelIdxToMode(accelIdx_)));
    std::string bi = trUtf8(uiLang_, StrId::SetPipeBuiltinName);
    const InstalledModel* vm = findInstalledById(selectedVisionId_);
    const InstalledModel* tm = findInstalledById(selectedTranslateId_);
    if (!vm) return bi + " \xC2\xB7 " + std::string(trUtf8(uiLang_, StrId::SetPipeNoVisionInstalled));
    if (tm && tm->id != vm->id) {
        return bi + " \xC2\xB7 " + vm->displayName + " + " + tm->displayName + " (" + acc + ")";
    }
    return bi + " \xC2\xB7 " + vm->displayName + " (" + acc + ")";
}

bool SettingsWindow::hasPendingAiChanges() const {
    if (activeProvider_ != savedCfg_.ai.effectiveProvider()) return true;
    if (activeProvider_ == AiProvider::BuiltinLocal) {
        if (deletedActiveModel_) return true;
        std::string savedVid = modelMgr_ ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_) : savedCfg_.ai.activeVisionModelId;
        std::string savedTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_) : savedCfg_.ai.activeTranslateModelId;
        if (selectedVisionId_ != savedVid || selectedTranslateId_ != savedTid) return true;
        if (accelIdxToMode(accelIdx_) != accelIdxToMode(accelModeToIdx(savedCfg_.ai.managedLlama.accelMode))) return true;
        if (workingCfg_.ai.managedLlama.gpuLayers != savedCfg_.ai.managedLlama.gpuLayers ||
            workingCfg_.ai.managedLlama.ctxSize != savedCfg_.ai.managedLlama.ctxSize ||
            workingCfg_.ai.managedLlama.port != savedCfg_.ai.managedLlama.port ||
            workingCfg_.ai.managedLlama.translatePort != savedCfg_.ai.managedLlama.translatePort ||
            trimAscii(workingCfg_.ai.managedLlama.accelDevice) != trimAscii(savedCfg_.ai.managedLlama.accelDevice) ||
            normFlashAttn(workingCfg_.ai.managedLlama.flashAttn) != normFlashAttn(savedCfg_.ai.managedLlama.flashAttn) ||
            workingCfg_.ai.managedLlama.cpuThreads != savedCfg_.ai.managedLlama.cpuThreads ||
            normServerExe(workingCfg_.ai.managedLlama.serverExe) != normServerExe(savedCfg_.ai.managedLlama.serverExe) ||
            workingCfg_.ai.visionEnabled != savedCfg_.ai.visionEnabled) {
            return true;
        }
    } else if (activeProvider_ == AiProvider::ExternalLocal) {
        std::string ep = edExtEndpoint_ ? ui::getEditTextUtf8(edExtEndpoint_) : trimAscii(workingCfg_.ai.externalEndpoint);
        std::string m = edExtModel_ ? ui::getEditTextUtf8(edExtModel_) : trimAscii(workingCfg_.ai.externalModel);
        std::string tep = edExtTransEp_ ? ui::getEditTextUtf8(edExtTransEp_) : trimAscii(workingCfg_.ai.externalTranslateEndpoint);
        std::string tm = edExtTransModel_ ? ui::getEditTextUtf8(edExtTransModel_) : trimAscii(workingCfg_.ai.externalTranslateModel);
        std::string k = edExtApiKey_ ? ui::getEditTextUtf8(edExtApiKey_) : trimAscii(workingCfg_.ai.externalApiKey);
        if (normExtEndpoint(ep) != normExtEndpoint(savedCfg_.ai.externalEndpoint) ||
            m != trimAscii(savedCfg_.ai.externalModel) ||
            tep != trimAscii(savedCfg_.ai.externalTranslateEndpoint) ||
            tm != trimAscii(savedCfg_.ai.externalTranslateModel) ||
            k != trimAscii(savedCfg_.ai.externalApiKey) ||
            workingCfg_.ai.externalVisionEnabled != savedCfg_.ai.externalVisionEnabled) {
            return true;
        }
    } else if (activeProvider_ == AiProvider::CloudApi) {
        std::string ep = edCloudEndpoint_ ? ui::getEditTextUtf8(edCloudEndpoint_) : trimAscii(workingCfg_.ai.cloudEndpoint);
        std::string m = edCloudModel_ ? ui::getEditTextUtf8(edCloudModel_) : trimAscii(workingCfg_.ai.cloudModel);
        std::string k = edCloudApiKey_ ? ui::getEditTextUtf8(edCloudApiKey_) : trimAscii(workingCfg_.ai.cloudApiKey);
        if (ep != trimAscii(savedCfg_.ai.cloudEndpoint) ||
            m != trimAscii(savedCfg_.ai.cloudModel) ||
            k != trimAscii(savedCfg_.ai.cloudApiKey) ||
            workingCfg_.ai.cloudVisionEnabled != savedCfg_.ai.cloudVisionEnabled) {
            return true;
        }
    }
    return false;
}

bool SettingsWindow::hasPendingChanges() const {
    if (hasPendingAiChanges()) return true;

    // Advanced & shared AI settings
    if (workingCfg_.ai.timeoutMs != savedCfg_.ai.timeoutMs ||
        normHfMirror(workingCfg_.ai.hfMirrorUrl) != normHfMirror(savedCfg_.ai.hfMirrorUrl) ||
        trimAscii(workingCfg_.ai.hfToken) != trimAscii(savedCfg_.ai.hfToken)) {
        return true;
    }

    // Managed llama advanced fields (editable via Advanced Settings regardless of active provider)
    if (accelIdxToMode(accelIdx_) != accelIdxToMode(accelModeToIdx(savedCfg_.ai.managedLlama.accelMode)) ||
        workingCfg_.ai.managedLlama.gpuLayers != savedCfg_.ai.managedLlama.gpuLayers ||
        workingCfg_.ai.managedLlama.ctxSize != savedCfg_.ai.managedLlama.ctxSize ||
        workingCfg_.ai.managedLlama.port != savedCfg_.ai.managedLlama.port ||
        workingCfg_.ai.managedLlama.translatePort != savedCfg_.ai.managedLlama.translatePort ||
        trimAscii(workingCfg_.ai.managedLlama.accelDevice) != trimAscii(savedCfg_.ai.managedLlama.accelDevice) ||
        normFlashAttn(workingCfg_.ai.managedLlama.flashAttn) != normFlashAttn(savedCfg_.ai.managedLlama.flashAttn) ||
        workingCfg_.ai.managedLlama.cpuThreads != savedCfg_.ai.managedLlama.cpuThreads ||
        normServerExe(workingCfg_.ai.managedLlama.serverExe) != normServerExe(savedCfg_.ai.managedLlama.serverExe)) {
        return true;
    }

    // Preserved External / Cloud profile edits (persisted by buildFinalConfig even if another provider is selected)
    {
        std::string extEp  = edExtEndpoint_   ? ui::getEditTextUtf8(edExtEndpoint_)   : trimAscii(workingCfg_.ai.externalEndpoint);
        std::string extMd  = edExtModel_      ? ui::getEditTextUtf8(edExtModel_)      : trimAscii(workingCfg_.ai.externalModel);
        std::string extTep = edExtTransEp_    ? ui::getEditTextUtf8(edExtTransEp_)    : trimAscii(workingCfg_.ai.externalTranslateEndpoint);
        std::string extTm  = edExtTransModel_ ? ui::getEditTextUtf8(edExtTransModel_) : trimAscii(workingCfg_.ai.externalTranslateModel);
        std::string extKey = edExtApiKey_     ? ui::getEditTextUtf8(edExtApiKey_)     : trimAscii(workingCfg_.ai.externalApiKey);
        if (normExtEndpoint(extEp) != normExtEndpoint(savedCfg_.ai.externalEndpoint) ||
            extMd != trimAscii(savedCfg_.ai.externalModel) ||
            extTep != trimAscii(savedCfg_.ai.externalTranslateEndpoint) ||
            extTm != trimAscii(savedCfg_.ai.externalTranslateModel) ||
            extKey != trimAscii(savedCfg_.ai.externalApiKey)) {
            return true;
        }
        std::string cldEp  = edCloudEndpoint_ ? ui::getEditTextUtf8(edCloudEndpoint_) : trimAscii(workingCfg_.ai.cloudEndpoint);
        std::string cldMd  = edCloudModel_    ? ui::getEditTextUtf8(edCloudModel_)    : trimAscii(workingCfg_.ai.cloudModel);
        std::string cldKey = edCloudApiKey_   ? ui::getEditTextUtf8(edCloudApiKey_)   : trimAscii(workingCfg_.ai.cloudApiKey);
        if (cldEp != trimAscii(savedCfg_.ai.cloudEndpoint) ||
            cldMd != trimAscii(savedCfg_.ai.cloudModel) ||
            cldKey != trimAscii(savedCfg_.ai.cloudApiKey)) {
            return true;
        }
        if (workingCfg_.ai.visionEnabled != savedCfg_.ai.visionEnabled ||
            workingCfg_.ai.externalVisionEnabled != savedCfg_.ai.externalVisionEnabled ||
            workingCfg_.ai.cloudVisionEnabled != savedCfg_.ai.cloudVisionEnabled) {
            return true;
        }
    }

    // General tab settings
    const auto& presets = shortcutPresets();
    int savedShortcutIdx = 0;
    for (size_t i = 0; i < presets.size(); ++i) {
        if (presets[i].vks == savedCfg_.shortcutVks) { savedShortcutIdx = static_cast<int>(i); break; }
    }
    if (shortcutIdx_ != savedShortcutIdx) return true;

    int rawHold = edHoldMs_ ? std::atoi(ui::getEditTextUtf8(edHoldMs_).c_str()) : savedCfg_.holdMs;
    int curHold = std::max(50, std::min(2000, rawHold > 0 ? rawHold : 200));
    int savedHold = std::max(50, std::min(2000, savedCfg_.holdMs > 0 ? savedCfg_.holdMs : 200));
    if (curHold != savedHold) return true;

    if (prefetchOn_ != savedCfg_.shouldPrefetchOnPress()) return true;
    if (launchAtStartup_ != savedCfg_.launchAtStartup) return true;
    if (startMinimized_ != savedCfg_.startMinimized) return true;

    int savedThemeIdx = (savedCfg_.theme == "dark") ? 1 : (savedCfg_.theme == "light" ? 2 : 0);
    if (themeIdx_ != savedThemeIdx) return true;

    const auto& uiLangs = uiLanguagePresets();
    int savedUiLangIdx = 0;
    for (size_t i = 0; i < uiLangs.size(); ++i) {
        if (toLowerAscii(uiLangs[i].code) == toLowerAscii(savedCfg_.uiLanguage)) {
            savedUiLangIdx = static_cast<int>(i);
            break;
        }
    }
    if (uiLangIdx_ != savedUiLangIdx) return true;

    const auto& targetLangs = targetLangPresets();
    int savedTargetIdx = 0;
    for (size_t i = 0; i < targetLangs.size(); ++i) {
        if (toLowerAscii(targetLangs[i].value) == toLowerAscii(savedCfg_.targetLanguage)) {
            savedTargetIdx = static_cast<int>(i);
            break;
        }
    }
    if (targetLangIdx_ != savedTargetIdx) return true;

    std::vector<std::string> savedSrcs;
    for (const auto& s : savedCfg_.sourceLanguages) {
        std::string norm = normalizeSourceLanguageCode(s);
        if (!norm.empty() && std::find(savedSrcs.begin(), savedSrcs.end(), norm) == savedSrcs.end()) {
            savedSrcs.push_back(norm);
        }
    }
    if (savedSrcs.empty()) savedSrcs.push_back("en");
    std::vector<std::string> curSrcs = sourceLanguages_.empty() ? std::vector<std::string>{ "en" } : sourceLanguages_;
    if (curSrcs != savedSrcs) return true;

    int savedAccentIdx = (toLowerAscii(savedCfg_.ttsAccent) == "uk") ? 1 : 0;
    if (ttsAccentIdx_ != savedAccentIdx) return true;

    if (autoRead_ != savedCfg_.autoReadOnHover) return true;
    if (autoDismiss_ != savedCfg_.autoDismissOnLeave) return true;

    // Dictionaries tab settings
    if (dictList_ != savedCfg_.dictionaries) return true;

    return false;
}

void SettingsWindow::startHardwareProbe() {
    std::string serverExe = workingCfg_.ai.managedLlama.serverExe.empty()
        ? "runtime/llama-server.exe" : workingCfg_.ai.managedLlama.serverExe;
    if (LocalRuntimeManager::tryGetCachedHardwareAccel(serverExe, hwInv_)) {
        if (advDlg_ && advDlg_->isOpen()) {
            advDlg_->updateHardwareInventory(hwInv_);
        }
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    auto mb = mailbox_;
    if (!mb) return;
    std::thread([mb, serverExe]() {
        HardwareAccelInventory inv = LocalRuntimeManager::probeHardwareAccel(serverExe, &mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::HwProbe;
        m.ok = inv.probed;
        m.hwInv = std::move(inv);
        { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    }).detach();
}

void SettingsWindow::triggerExternalAutoDetect() {
    externalStatusText_ = trW(uiLang_, StrId::SetStatusScanningExt);
    externalStatusKind_ = 1;
    InvalidateRect(hwnd_, nullptr, FALSE);
    auto mb = mailbox_;
    if (!mb) return;
    UiLang langSnap = uiLang_;
    std::thread([mb, langSnap]() {
        auto det = LocalRuntimeManager::probeExternalServers(&mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::AutoDetectExternal;
        m.ok = det.found;
        if (det.found) {
            std::wstring detLbl = utf8ToWide(det.runtimeName + (det.suggestedVlmModel.empty() ? "" : (" \xC2\xB7 " + det.suggestedVlmModel)));
            m.text = wideToUtf8(trFmtW(langSnap, StrId::SetStatusDetectedFmt, detLbl));
        } else {
            m.text = trUtf8(langSnap, StrId::SetStatusNoExtFound);
        }
        m.endpoint = std::move(det.endpoint);
        m.suggestedModel = std::move(det.suggestedVlmModel);
        { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    }).detach();
}

void SettingsWindow::triggerProviderTestConnection() {
    if (activeProvider_ == AiProvider::Off) return;
    if (activeProvider_ == AiProvider::ExternalLocal) saveExternalEditsToConfig();
    else if (activeProvider_ == AiProvider::CloudApi) saveCloudEditsToConfig();

    AppConfig preview = buildFinalConfig();
    int target = 0;
    if (activeProvider_ == AiProvider::BuiltinLocal) {
        target = 0;
        builtinStatusText_ = trW(uiLang_, StrId::SetStatusTestingBuiltin);
        builtinStatusKind_ = 1;
    } else if (activeProvider_ == AiProvider::ExternalLocal) {
        target = 1;
        externalStatusText_ = trW(uiLang_, StrId::SetStatusTestingExt);
        externalStatusKind_ = 1;
    } else {
        target = 2;
        cloudStatusText_ = trW(uiLang_, StrId::SetStatusTestingCloud);
        cloudStatusKind_ = 1;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);

    std::string ep = preview.ai.effectivePrimaryEndpoint();
    std::string md = preview.ai.effectivePrimaryModel();
    std::string key = preview.ai.effectivePrimaryApiKey();
    auto mb = mailbox_;
    if (!mb) return;
    std::thread([mb, target, ep, md, key]() {
        std::string msgStr;
        bool ok = AiClient::testConnection(ep, md, key, msgStr, &mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::TestConn;
        m.connTarget = target;
        m.ok = ok;
        m.text = std::move(msgStr);
        { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    }).detach();
}

void SettingsWindow::startOfficialDownload(const OfficialModelSpec& spec) {
    if (!modelMgr_ || modelMgr_->isDownloading()) return;
    if (modelMgr_->startDownloadOfficial(spec, workingCfg_.ai.hfMirrorUrl, workingCfg_.ai.hfToken)) {
        dlSnap_ = modelMgr_->downloadState();
        footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt, utf8ToWide(spec.displayName), L"0");
        footerNoticeKind_ = 1;
        computeLayout();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::startMarketLookup() {
    if (marketBusy_) return;
    std::string raw = ui::getEditTextUtf8(edMarketQuery_);
    std::string repoOrQuery, quantHint;
    parseMarketInput(raw, repoOrQuery, quantHint);
    if (repoOrQuery.empty()) {
        marketStatus_ = trW(uiLang_, StrId::SetMarketEnterRepoHint);
        marketStatusKind_ = 3;
        computeLayout();
        positionNativeEdits();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    if (repoOrQuery.find('/') != std::string::npos) {
        startMarketInspect(repoOrQuery, quantHint);
        return;
    }

    marketBusy_ = true;
    marketSearchHits_.clear();
    marketInspect_ = {};
    marketStatus_ = trW(uiLang_, StrId::SetMarketSearching);
    marketStatusKind_ = 1;
    computeLayout();
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);

    std::string hfBase = workingCfg_.ai.hfMirrorUrl;
    std::string hfTok = workingCfg_.ai.hfToken;
    auto mb = mailbox_;
    if (!mb) return;
    UiLang langSnap = uiLang_;
    std::thread([mb, repoOrQuery, hfBase, hfTok, langSnap]() {
        std::vector<MarketSearchHit> hits;
        std::string err;
        bool ok = ModelManager::searchMarketRepos(repoOrQuery, hfBase, hfTok, hits, err, &mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::MarketSearch;
        m.ok = ok;
        m.text = ok ? wideToUtf8(trFmtW(langSnap, StrId::SetMarketFoundReposFmt, std::to_wstring(hits.size()))) : err;
        m.searchHits = std::move(hits);
        { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    }).detach();
}

void SettingsWindow::startMarketInspect(const std::string& repoId, const std::string& quantHint) {
    if (marketBusy_) return;
    marketBusy_ = true;
    marketInspect_ = {};
    marketStatus_ = trFmtW(uiLang_, StrId::SetMarketFetchingFilesFmt, utf8ToWide(repoId));
    marketStatusKind_ = 1;
    computeLayout();
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);

    std::string hfBase = workingCfg_.ai.hfMirrorUrl;
    std::string hfTok = workingCfg_.ai.hfToken;
    auto mb = mailbox_;
    if (!mb) return;
    UiLang langSnap = uiLang_;
    std::thread([mb, repoId, quantHint, hfBase, hfTok, langSnap]() {
        MarketRepoInspect insp = ModelManager::inspectMarketRepo(repoId, quantHint, hfBase, hfTok, &mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::MarketInspect;
        m.ok = insp.ok;
        m.text = insp.ok ? wideToUtf8(trFmtW(langSnap, StrId::SetMarketFoundQuantsFmt, std::to_wstring(insp.modelFiles.size()))) : insp.error;
        m.inspect = std::move(insp);
        { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    }).detach();
}

void SettingsWindow::startMarketDownload() {
    if (!modelMgr_ || modelMgr_->isDownloading() || !marketInspect_.ok || marketInspect_.modelFiles.empty()) return;
    int qi = std::max(0, std::min<int>(selectedQuantIdx_, static_cast<int>(marketInspect_.modelFiles.size()) - 1));
    const auto& mf = marketInspect_.modelFiles[qi];

    std::string mmFile;
    uint64_t total = mf.sizeBytes;
    if (marketIncludeVision_ && !marketInspect_.mmprojFiles.empty()) {
        int mi = std::max(0, std::min<int>(marketInspect_.defaultMmprojIdx, static_cast<int>(marketInspect_.mmprojFiles.size()) - 1));
        mmFile = marketInspect_.mmprojFiles[mi].filename;
        total += marketInspect_.mmprojFiles[mi].sizeBytes;
    }

    ModelRole role = mmFile.empty() ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate;
    if (modelMgr_->startDownloadCustom(marketInspect_.repoId, "", mf.filename, mmFile, total,
                                       role, marketDedicatedMt_,
                                       workingCfg_.ai.hfMirrorUrl, workingCfg_.ai.hfToken)) {
        dlSnap_ = modelMgr_->downloadState();
        footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt, utf8ToWide(dlSnap_.displayName), L"0");
        footerNoticeKind_ = 1;
        computeLayout();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::drainAsyncMailbox() {
    if (!mailbox_) return;
    std::deque<AsyncMsg> batch;
    {
        std::lock_guard<std::mutex> lock(mailbox_->mu);
        batch.swap(mailbox_->items);
    }
    bool needLayout = false;
    for (auto& m : batch) {
        switch (m.type) {
            case AsyncMsg::Type::HwProbe:
                hwInv_ = std::move(m.hwInv);
                if (advDlg_ && advDlg_->isOpen()) {
                    advDlg_->updateHardwareInventory(hwInv_);
                }
                break;

            case AsyncMsg::Type::AutoDetectExternal:
                if (m.ok) {
                    ui::setEditTextUtf8(edExtEndpoint_, m.endpoint);
                    if (!m.suggestedModel.empty()) ui::setEditTextUtf8(edExtModel_, m.suggestedModel);
                    saveExternalEditsToConfig();
                    needLayout = true;
                }
                externalStatusText_ = utf8ToWide(m.text);
                externalStatusKind_ = m.ok ? 2 : 3;
                break;

            case AsyncMsg::Type::TestConn:
                if (m.connTarget == 0) {
                    builtinStatusText_ = utf8ToWide(m.text);
                    builtinStatusKind_ = m.ok ? 2 : 3;
                } else if (m.connTarget == 1) {
                    externalStatusText_ = utf8ToWide(m.text);
                    externalStatusKind_ = m.ok ? 2 : 3;
                } else {
                    cloudStatusText_ = utf8ToWide(m.text);
                    cloudStatusKind_ = m.ok ? 2 : 3;
                }
                break;

            case AsyncMsg::Type::MarketSearch:
                marketBusy_ = false;
                marketSearchHits_ = std::move(m.searchHits);
                marketStatus_ = utf8ToWide(m.text);
                marketStatusKind_ = m.ok ? 2 : 3;
                needLayout = true;
                break;

            case AsyncMsg::Type::MarketInspect:
                marketBusy_ = false;
                marketInspect_ = std::move(m.inspect);
                selectedQuantIdx_ = std::max(0, marketInspect_.defaultModelIdx);
                marketIncludeVision_ = !marketInspect_.mmprojFiles.empty();
                marketDedicatedMt_ = marketInspect_.suggestedDedicatedMt;
                marketStatus_ = utf8ToWide(m.text);
                marketStatusKind_ = m.ok ? 2 : 3;
                needLayout = true;
                break;

            case AsyncMsg::Type::DownloadUpdate: {
                bool wasActive = dlSnap_.active;
                dlSnap_ = m.dlSnap;
                if (wasActive && !dlSnap_.active && dlSnap_.finished) {
                    refreshInstalledModels();
                    if (dlSnap_.ok) {
                        footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDownloadedModelFmt, utf8ToWide(dlSnap_.displayName));
                        footerNoticeKind_ = 2;
                    } else if (dlSnap_.cancelled) {
                        footerNotice_ = trW(uiLang_, StrId::SetFooterDownloadCancelled);
                        footerNoticeKind_ = 0;
                    } else {
                        footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDownloadFailedFmt, utf8ToWide(dlSnap_.error));
                        footerNoticeKind_ = 3;
                    }
                    needLayout = true;
                }
                break;
            }

            case AsyncMsg::Type::DictDownloadUpdate: {
                bool wasActive = dictDlSnap_.active;
                dictDlSnap_ = m.dictDlSnap;
                if (wasActive && !dictDlSnap_.active && dictDlSnap_.finished) {
                    if (dictDlSnap_.ok && !dictDlSnap_.installedPath.empty()) {
                        std::string norm = dictDlSnap_.installedPath;
                        std::replace(norm.begin(), norm.end(), '\\', '/');
                        bool exists = false;
                        for (const auto& d : dictList_) {
                            std::string dn = d;
                            std::replace(dn.begin(), dn.end(), '\\', '/');
                            if (toLowerAscii(dn) == toLowerAscii(norm)) { exists = true; break; }
                        }
                        if (!exists) {
                            dictList_.push_back(norm);
                            refreshDictFileSizes();
                            if (selectedDictIdx_ < 0) selectedDictIdx_ = 0;
                        }
                        footerNotice_ = L"\x2713 " + utf8ToWide(dictDlSnap_.displayName);
                        footerNoticeKind_ = 2;
                    } else if (dictDlSnap_.cancelled) {
                        footerNotice_ = trW(uiLang_, StrId::Cancel);
                        footerNoticeKind_ = 0;
                    } else {
                        footerNotice_ = utf8ToWide(dictDlSnap_.error);
                        footerNoticeKind_ = 3;
                    }
                    needLayout = true;
                }
                break;
            }

            case AsyncMsg::Type::DeleteDone: {
                if (m.ok) {
                    std::string prevSavedVid = modelMgr_ ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_) : savedCfg_.ai.activeVisionModelId;
                    std::string prevSavedTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_) : savedCfg_.ai.activeTranslateModelId;
                    if (m.deletedModelId == prevSavedVid || m.deletedModelId == prevSavedTid ||
                        m.deletedModelId == savedCfg_.ai.activeVisionModelId || m.deletedModelId == savedCfg_.ai.activeTranslateModelId) {
                        deletedActiveModel_ = true;
                    }
                    if (selectedVisionId_ == m.deletedModelId) selectedVisionId_.clear();
                    if (selectedTranslateId_ == m.deletedModelId) selectedTranslateId_.clear();
                    refreshInstalledModels();
                    if (selectedVisionId_.empty()) {
                        for (const auto& inst : installedModels_) {
                            if (inst.hasVision()) { selectedVisionId_ = inst.id; break; }
                        }
                    }
                    if (activeProvider_ == AiProvider::BuiltinLocal) applyBuiltinSelectionToWorkingConfig();
                    footerNotice_ = m.deletedFilesOnDisk
                        ? trFmtW(uiLang_, StrId::SetFooterDeletedFreedFmt, utf8ToWide(m.deletedDisplayName), utf8ToWide(formatBytesHuman(m.freedBytes)))
                        : trFmtW(uiLang_, StrId::SetFooterRemovedFromLibFmt, utf8ToWide(m.deletedDisplayName));
                    footerNoticeKind_ = 2;
                    needLayout = true;
                } else {
                    footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDeleteFailedFmt,
                                           utf8ToWide(m.text.empty() ? "Could not remove model files" : m.text));
                    footerNoticeKind_ = 3;
                }
                break;
            }
        }
    }
    if (needLayout) {
        computeLayout();
        positionNativeEdits();
    }
    if (!batch.empty() && hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

} // namespace hoverdict
