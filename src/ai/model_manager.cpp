#include "ai/model_manager.h"
#include "ai/model_internal.h"
#include "ai/runtime_internal.h"
#include "common/fs_utils.h"
#include "common/json_lite.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <filesystem>

namespace hoverdict {

namespace {

using namespace model_detail;

std::string matchInstalledModel(const std::string& activeId,
                                const std::string& cfgPath,
                                const std::string& cfgAlias,
                                const std::vector<InstalledModel>& installed) {
    if (!activeId.empty()) {
        for (const auto& m : installed) if (m.id == activeId) return m.id;
    }
    std::string pathNorm = normalizePathForCompare(cfgPath);
    std::string fileNorm = toLowerAscii(extractFileName(cfgPath));
    for (const auto& m : installed) {
        if (!pathNorm.empty() && normalizePathForCompare(m.modelPath) == pathNorm) return m.id;
        if (!fileNorm.empty() && toLowerAscii(extractFileName(m.modelPath)) == fileNorm) return m.id;
    }
    std::string aliasNorm = toLowerAscii(cfgAlias);
    if (!aliasNorm.empty()) {
        for (const auto& m : installed) {
            if (toLowerAscii(m.alias) == aliasNorm || toLowerAscii(m.id) == aliasNorm) return m.id;
        }
    }
    return {};
}

const char* roleToManifestString(ModelRole role) {
    switch (role) {
        case ModelRole::TranslatorOnly:    return "translator";
        case ModelRole::SpeechRecognition: return "speech";
        case ModelRole::VisionAndTranslate:
        default:                           return "vlm";
    }
}

ModelRole parseManifestRole(const std::string& rawRole, bool hasMmproj, const std::string& nameHint) {
    std::string low = toLowerAscii(trimAscii(rawRole));
    if (low == "speech" || isSpeechModelName(nameHint)) return ModelRole::SpeechRecognition;
    if (low == "translator" || !hasMmproj) return ModelRole::TranslatorOnly;
    return ModelRole::VisionAndTranslate;
}

} // namespace

ModelManager::ModelManager(std::wstring modelsDir)
    : modelsDirOverride_(std::move(modelsDir)) {}

ModelManager::~ModelManager() {
    cancelDownload();
}

std::wstring ModelManager::modelsDir() const {
    return modelsDirOverride_.empty()
        ? pathToWide((fsPathFromUtf8(platform::getUserDataDirUtf8()) / "models").make_preferred())
        : modelsDirOverride_;
}

std::string ModelManager::modelsDirUtf8() const {
    return wideToUtf8(modelsDir());
}

std::wstring ModelManager::manualRegistryPath() const {
    return pathToWide((fsPathFromWide(modelsDir()) / "manual_models.json").make_preferred());
}

std::string ModelManager::toStoredPathUtf8(const std::wstring& absPath) const {
    return modelsDirOverride_.empty() ? hoverdict::toStoredPathUtf8(absPath) : wideToUtf8(absPath);
}

bool ModelManager::writeModelManifest(const std::wstring& folderW, const InstalledModel& m) const {
    ensureDirRecursiveW(folderW);
    JsonValue obj = JsonValue::object();
    obj["id"] = m.id;
    obj["display_name"] = m.displayName;
    obj["alias"] = m.alias;
    obj["role"] = roleToManifestString(m.role);
    obj["is_dedicated_mt"] = m.isDedicatedMt;
    obj["source"] = m.source;
    obj["hf_repo"] = m.hfRepo;
    obj["model_file"] = extractFileName(m.modelPath);
    obj["mmproj_file"] = m.mmprojPath.empty() ? "" : extractFileName(m.mmprojPath);
    return writeJsonFileW(pathToWide((fsPathFromWide(folderW) / "model.json").make_preferred()), obj);
}

bool ModelManager::readModelManifest(const std::wstring& manifestPath, InstalledModel& out) const {
    JsonValue obj;
    if (!readJsonFileW(manifestPath, obj) || !obj.isObject()) return false;

    std::filesystem::path folderPath = fsPathFromWide(manifestPath).parent_path();
    std::wstring folderW = pathToWide(folderPath);

    std::string modelFile = obj.get("model_file").asString();
    std::string mmprojFile = obj.get("mmproj_file").asString();
    if (modelFile.empty()) return false;

    std::wstring modelAbs = pathToWide((folderPath / fsPathFromUtf8(modelFile)).make_preferred());
    if (!fileExistsW(modelAbs)) return false;

    std::wstring mmprojAbs;
    if (!mmprojFile.empty()) {
        mmprojAbs = pathToWide((folderPath / fsPathFromUtf8(mmprojFile)).make_preferred());
        if (!fileExistsW(mmprojAbs)) mmprojAbs.clear();
    }

    out.id = obj.get("id").asStringOr(sanitizeModelSlug(wideToUtf8(folderW)));
    out.displayName = obj.get("display_name").asStringOr(out.id);
    out.alias = obj.get("alias").asStringOr(out.id);
    std::string roleStr = obj.get("role").asStringOr("vlm");
    out.hfRepo = obj.get("hf_repo").asString();
    out.role = parseManifestRole(roleStr, !mmprojAbs.empty(), out.displayName + " " + out.hfRepo);
    out.isDedicatedMt = obj.get("is_dedicated_mt").asBool(isDedicatedMtModelName(out.displayName + " " + out.hfRepo));
    out.source = obj.get("source").asStringOr("market");
    out.modelPath = toStoredPathUtf8(modelAbs);
    out.mmprojPath = mmprojAbs.empty() ? "" : toStoredPathUtf8(mmprojAbs);
    out.folderPath = toStoredPathUtf8(folderW);
    out.modelBytes = getFileSize64W(modelAbs);
    out.mmprojBytes = mmprojAbs.empty() ? 0 : getFileSize64W(mmprojAbs);
    out.totalBytes = out.modelBytes + out.mmprojBytes;
    return true;
}

std::vector<InstalledModel> ModelManager::loadManualRegistry() const {
    std::vector<InstalledModel> list;
    JsonValue root;
    if (!readJsonFileW(manualRegistryPath(), root) || !root.isArray()) return list;

    for (const auto& item : root.asArray()) {
        if (!item.isObject()) continue;
        InstalledModel m;
        m.id = item.get("id").asString();
        m.displayName = item.get("display_name").asString();
        m.alias = item.get("alias").asStringOr(m.id);
        std::string rawRole = item.get("role").asStringOr("translator");
        m.isDedicatedMt = item.get("is_dedicated_mt").asBool(false);
        m.source = "manual";
        m.modelPath = item.get("model_path").asString();
        m.mmprojPath = item.get("mmproj_path").asString();

        std::wstring mAbs = resolvePathW(m.modelPath);
        if (m.id.empty() || !fileExistsW(mAbs)) continue;
        m.modelBytes = getFileSize64W(mAbs);
        if (!m.mmprojPath.empty()) {
            std::wstring pAbs = resolvePathW(m.mmprojPath);
            if (fileExistsW(pAbs)) m.mmprojBytes = getFileSize64W(pAbs);
            else m.mmprojPath.clear();
        }
        m.totalBytes = m.modelBytes + m.mmprojBytes;
        m.role = parseManifestRole(rawRole, !m.mmprojPath.empty(), m.displayName);
        list.push_back(std::move(m));
    }
    return list;
}

bool ModelManager::saveManualRegistry(const std::vector<InstalledModel>& items) const {
    ensureDirRecursiveW(modelsDir());
    JsonValue arr = JsonValue::array();
    for (const auto& m : items) {
        JsonValue o = JsonValue::object();
        o["id"] = m.id;
        o["display_name"] = m.displayName;
        o["alias"] = m.alias;
        o["role"] = roleToManifestString(m.role);
        o["is_dedicated_mt"] = m.isDedicatedMt;
        o["model_path"] = m.modelPath;
        o["mmproj_path"] = m.mmprojPath;
        arr.push_back(std::move(o));
    }
    return writeJsonFileW(manualRegistryPath(), arr);
}

std::vector<InstalledModel> ModelManager::scanInstalledModels() const {
    std::vector<InstalledModel> result;
    std::wstring baseDir = modelsDir();
    auto hasId = [&](const std::string& id) {
        return std::any_of(result.begin(), result.end(), [&](const InstalledModel& m) { return m.id == id; });
    };

    if (dirExistsW(baseDir)) {
        std::error_code ec;
        std::vector<std::wstring> flatModels, flatMmprojs;
        for (const auto& entry : std::filesystem::directory_iterator(fsPathFromWide(baseDir), ec)) {
            if (ec) break;
            std::filesystem::path fullPath = entry.path();
            std::wstring full = pathToWide(fullPath);
            std::string nameUtf8 = pathToUtf8(fullPath.filename());

            std::error_code typeEc;
            if (entry.is_directory(typeEc)) {
                std::wstring manifest = pathToWide((fullPath / "model.json").make_preferred());
                InstalledModel m;
                if (fileExistsW(manifest) && readModelManifest(manifest, m)) {
                    if (!hasId(m.id)) result.push_back(std::move(m));
                } else {
                    std::wstring mainG, mmG;
                    std::error_code subEc;
                    for (const auto& sub : std::filesystem::directory_iterator(fullPath, subEc)) {
                        if (subEc) break;
                        std::error_code fEc;
                        if (!sub.is_regular_file(fEc)) continue;
                        std::string fn = toLowerAscii(pathToUtf8(sub.path().filename()));
                        if (fn.size() <= 5 || fn.compare(fn.size() - 5, 5, ".gguf") != 0) continue;
                        if (fn.find("mmproj") != std::string::npos) {
                            if (mmG.empty()) mmG = pathToWide(sub.path());
                        } else if (mainG.empty()) {
                            mainG = pathToWide(sub.path());
                        }
                    }
                    if (!mainG.empty()) {
                        InstalledModel dm;
                        dm.id = sanitizeModelSlug(nameUtf8);
                        dm.displayName = nameUtf8;
                        dm.alias = dm.id;
                        dm.role = isSpeechModelName(dm.displayName)
                            ? ModelRole::SpeechRecognition
                            : (mmG.empty() ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate);
                        dm.isDedicatedMt = isDedicatedMtModelName(dm.displayName);
                        dm.source = "bundled";
                        dm.modelPath = toStoredPathUtf8(mainG);
                        dm.mmprojPath = mmG.empty() ? "" : toStoredPathUtf8(mmG);
                        dm.folderPath = toStoredPathUtf8(full);
                        dm.modelBytes = getFileSize64W(mainG);
                        dm.mmprojBytes = mmG.empty() ? 0 : getFileSize64W(mmG);
                        dm.totalBytes = dm.modelBytes + dm.mmprojBytes;
                        if (!hasId(dm.id)) result.push_back(std::move(dm));
                    }
                }
            } else if (entry.is_regular_file(typeEc)) {
                std::string low = toLowerAscii(nameUtf8);
                if (low.size() > 5 && low.compare(low.size() - 5, 5, ".gguf") == 0) {
                    (low.find("mmproj") != std::string::npos ? flatMmprojs : flatModels).push_back(full);
                }
            }
        }

        auto manualEntries = loadManualRegistry();
        auto normSlashes = [](std::string p) {
            std::replace(p.begin(), p.end(), '\\', '/');
            return p;
        };
        auto isManualPath = [&](const std::string& storedPath) {
            const std::string ns = normSlashes(storedPath);
            for (const auto& me : manualEntries) {
                if (asciiCaseInsensitiveEquals(normSlashes(me.modelPath), ns)) return true;
            }
            return false;
        };

        for (const auto& mf : flatModels) {
            std::string storedPath = toStoredPathUtf8(mf);
            if (isManualPath(storedPath)) continue;

            std::string fname = extractFileName(wideToUtf8(mf));
            std::string low = toLowerAscii(fname);
            const bool isSpeech = isSpeechModelName(fname);
            InstalledModel m;
            m.source = "bundled";
            m.modelPath = std::move(storedPath);
            m.modelBytes = getFileSize64W(mf);

            if ((isSpeech || ai_detail::isLikelyVisionModelName(fname)) && !flatMmprojs.empty()) {
                std::wstring chosenMm = flatMmprojs[0];
                for (const auto& mm : flatMmprojs) {
                    std::string mmLow = toLowerAscii(extractFileName(wideToUtf8(mm)));
                    if (isSpeech && isSpeechModelName(mmLow)) {
                        chosenMm = mm;
                        break;
                    }
                    if (low.find("qwen3-vl-4b") != std::string::npos && mmLow.find("4b") != std::string::npos) {
                        chosenMm = mm;
                        break;
                    }
                }
                m.mmprojPath = toStoredPathUtf8(chosenMm);
                m.mmprojBytes = getFileSize64W(chosenMm);
            }

            if (low.find("qwen3-vl-4b") != std::string::npos || low.find("qwen3vl-4b") != std::string::npos) {
                const auto* spec = findOfficialModelById("qwen3-vl-4b");
                m.id = "qwen3-vl-4b";
                m.displayName = spec ? spec->displayName : "Qwen3-VL 4B";
                m.alias = "qwen3-vl-4b";
                m.hfRepo = spec ? spec->hfRepo : "";
            } else {
                m.id = sanitizeModelSlug(stripExtension(fname));
                m.displayName = stripExtension(fname);
                m.alias = m.id;
            }
            m.role = isSpeech
                ? ModelRole::SpeechRecognition
                : (m.mmprojPath.empty() ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate);
            m.isDedicatedMt = isDedicatedMtModelName(m.displayName);
            m.totalBytes = m.modelBytes + m.mmprojBytes;
            if (!hasId(m.id)) result.push_back(std::move(m));
        }

        for (auto& mm : manualEntries) {
            if (!hasId(mm.id)) result.push_back(std::move(mm));
        }
    } else {
        for (auto& mm : loadManualRegistry()) {
            if (!hasId(mm.id)) result.push_back(std::move(mm));
        }
    }
    std::sort(result.begin(), result.end(), [](const InstalledModel& a, const InstalledModel& b) {
        return (a.role != b.role) ? (a.role < b.role) : (toLowerAscii(a.displayName) < toLowerAscii(b.displayName));
    });
    return result;
}

uint64_t ModelManager::totalManagedStorageBytes(const std::vector<InstalledModel>& models) const {
    uint64_t total = 0;
    for (const auto& m : models) total += m.totalBytes;
    return total;
}

std::string ModelManager::matchActiveVisionId(const AppConfig& cfg,
                                              const std::vector<InstalledModel>& installed) const {
    return matchInstalledModel(cfg.ai.activeVisionModelId, cfg.ai.managedLlama.modelPath, cfg.ai.model, installed);
}

std::string ModelManager::matchActiveTranslateId(const AppConfig& cfg,
                                                 const std::vector<InstalledModel>& installed) const {
    if (!cfg.ai.activeTranslateModelId.empty()) {
        for (const auto& m : installed) if (m.id == cfg.ai.activeTranslateModelId) return m.id;
    }
    if (cfg.ai.mode != "local_split" && !cfg.ai.managedLlama.translateAutoStart) return {};
    return matchInstalledModel({}, cfg.ai.managedLlama.translateModelPath, cfg.ai.translateModel, installed);
}

void ModelManager::applyLocalModelSelection(AppConfig& cfg,
                                            const InstalledModel* visionModel,
                                            const InstalledModel* translateModel) {
    cfg.ai.enabled = true;
    cfg.ai.provider = "builtin_local";
    applyIdealManagedLlamaDefaults(cfg.ai.managedLlama);

    if (visionModel) {
        cfg.ai.activeVisionModelId = visionModel->id;
        cfg.ai.model = visionModel->alias.empty() ? visionModel->id : visionModel->alias;
        cfg.ai.visionEnabled = visionModel->hasVision();
        cfg.ai.endpoint = "http://127.0.0.1:" + std::to_string(cfg.ai.managedLlama.port) + "/v1/chat/completions";
        cfg.ai.managedLlama.autoStart = true;
        cfg.ai.managedLlama.modelPath = visionModel->modelPath;
        cfg.ai.managedLlama.mmprojPath = visionModel->mmprojPath;
        cfg.ai.managedLlama.modelAlias = cfg.ai.model;
    } else {
        cfg.ai.activeVisionModelId.clear();
        cfg.ai.managedLlama.autoStart = false;
        cfg.ai.managedLlama.modelPath.clear();
        cfg.ai.managedLlama.mmprojPath.clear();
        cfg.ai.managedLlama.modelAlias.clear();
    }

    if (translateModel && (!visionModel || translateModel->id != visionModel->id)) {
        cfg.ai.mode = "local_split";
        cfg.ai.activeTranslateModelId = translateModel->id;
        cfg.ai.translateIsDedicatedMt = translateModel->isDedicatedMt || isDedicatedMtModelName(translateModel->displayName);
        cfg.ai.translateModel = translateModel->alias.empty() ? translateModel->id : translateModel->alias;
        cfg.ai.translateEndpoint = "http://127.0.0.1:" + std::to_string(cfg.ai.managedLlama.translatePort) + "/v1/chat/completions";
        cfg.ai.managedLlama.translateAutoStart = true;
        cfg.ai.managedLlama.translateModelPath = translateModel->modelPath;
        cfg.ai.managedLlama.translateModelAlias = cfg.ai.translateModel;
    } else {
        cfg.ai.mode = "local_vlm";
        cfg.ai.activeTranslateModelId.clear();
        cfg.ai.translateIsDedicatedMt = false;
        cfg.ai.translateModel = cfg.ai.model;
        cfg.ai.translateEndpoint = cfg.ai.endpoint;
        cfg.ai.managedLlama.translateAutoStart = false;
        cfg.ai.managedLlama.translateModelPath.clear();
        cfg.ai.managedLlama.translateModelAlias.clear();
    }
}

bool ModelManager::addManualModel(const std::string& displayName,
                                  const std::string& modelPathUtf8,
                                  const std::string& mmprojPathUtf8,
                                  ModelRole role,
                                  bool isDedicatedMt,
                                  std::string& outModelId,
                                  std::string& outError) {
    std::string mp = trimAscii(modelPathUtf8);
    std::string mm = trimAscii(mmprojPathUtf8);
    if (mp.empty()) { outError = "Please select a .gguf model file"; return false; }
    std::wstring mpW = resolvePathW(mp);
    if (!fileExistsW(mpW)) { outError = "Model file does not exist"; return false; }
    if (!mm.empty() && !fileExistsW(resolvePathW(mm))) {
        outError = "Vision projector (mmproj) file does not exist";
        return false;
    }

    std::string name = trimAscii(displayName);
    if (name.empty()) name = stripExtension(extractFileName(mp));

    std::string baseId = "manual-" + sanitizeModelSlug(name);
    auto existing = loadManualRegistry();
    std::string id = baseId;
    int suffix = 2;
    while (std::any_of(existing.begin(), existing.end(), [&](const InstalledModel& e) { return e.id == id; })) {
        id = baseId + "-" + std::to_string(suffix++);
    }

    InstalledModel m;
    m.id = id;
    m.displayName = name;
    m.alias = sanitizeModelSlug(name);
    m.role = (role == ModelRole::SpeechRecognition || isSpeechModelName(name))
        ? ModelRole::SpeechRecognition
        : (mm.empty() ? ModelRole::TranslatorOnly : role);
    m.isDedicatedMt = isDedicatedMt || isDedicatedMtModelName(name);
    m.source = "manual";
    m.modelPath = toStoredPathUtf8(mpW);
    m.mmprojPath = mm.empty() ? "" : toStoredPathUtf8(resolvePathW(mm));

    existing.push_back(m);
    if (!saveManualRegistry(existing)) { outError = "Failed to save manual_models.json"; return false; }
    outModelId = id;
    return true;
}

bool ModelManager::deleteModel(const std::string& modelId,
                               bool deleteFilesOnDisk,
                               uint64_t* outBytesFreed,
                               std::string& outError) {
    if (outBytesFreed) *outBytesFreed = 0;
    auto installed = scanInstalledModels();
    auto it = std::find_if(installed.begin(), installed.end(), [&](const InstalledModel& m) { return m.id == modelId; });
    if (it == installed.end()) { outError = "Model not found"; return false; }
    const InstalledModel& target = *it;

    uint64_t freed = 0;
    auto tryDelete = [&](const std::string& pathUtf8, bool required) -> bool {
        if (pathUtf8.empty()) return true;
        std::wstring pW = resolvePathW(pathUtf8);
        if (!fileExistsW(pW)) return true;
        uint64_t sz = getFileSize64W(pW);
        std::error_code ec;
        if (!std::filesystem::remove(fsPathFromWide(pW), ec) || ec) {
            if (required) {
                outError = "Could not delete model file (in use or permission denied" +
                           (ec ? (": " + ec.message()) : std::string{}) + ")";
                return false;
            }
            return true;
        }
        freed += sz;
        return true;
    };

    if (target.source == "manual") {
        auto manuals = loadManualRegistry();
        manuals.erase(std::remove_if(manuals.begin(), manuals.end(),
                                     [&](const InstalledModel& m) { return m.id == modelId; }),
                      manuals.end());
        saveManualRegistry(manuals);
        if (deleteFilesOnDisk) {
            tryDelete(target.modelPath, false);
            tryDelete(target.mmprojPath, false);
        }
    } else {
        if (!tryDelete(target.modelPath, true)) return false;
        tryDelete(target.mmprojPath, false);
        if (!target.folderPath.empty()) {
            std::filesystem::path folderP = fsPathFromWide(resolvePathW(target.folderPath));
            std::error_code ec;
            std::filesystem::remove(folderP / "model.json", ec);
            for (const auto& entry : std::filesystem::directory_iterator(folderP, ec)) {
                if (ec) break;
                std::error_code fEc;
                if (entry.is_regular_file(fEc) &&
                    toLowerAscii(pathToUtf8(entry.path().extension())) == ".part") {
                    std::filesystem::remove(entry.path(), fEc);
                }
            }
            std::error_code rmEc;
            std::filesystem::remove(folderP, rmEc);
        }
    }
    if (outBytesFreed) *outBytesFreed = freed;
    return true;
}

const char* roleToManifestString(ModelRole role) {
    switch (role) {
        case ModelRole::TranslatorOnly:    return "translator";
        case ModelRole::SpeechRecognition: return "speech";
        case ModelRole::VisionAndTranslate:
        default:                           return "vlm";
    }
}

ModelRole parseManifestRole(const std::string& rawRole, bool hasMmproj, const std::string& nameHint) {
    std::string low = toLowerAscii(trimAscii(rawRole));
    if (low == "speech" || isSpeechModelName(nameHint)) return ModelRole::SpeechRecognition;
    if (low == "translator" || !hasMmproj) return ModelRole::TranslatorOnly;
    return ModelRole::VisionAndTranslate;
}

} // namespace hoverdict
