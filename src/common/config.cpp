#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/key_codes.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>

namespace hoverdict {

namespace {

struct KeyNameRow {
    int vk;
    const char* name;
    const char* alias1;
    const char* alias2;
};

constexpr KeyNameRow kSpecialKeys[] = {
    { KeyCode::Control,  "Ctrl",     "ctrl",     "control"    },
    { KeyCode::Alt,      "Alt",      "alt",      "menu"       },
    { KeyCode::Shift,    "Shift",    "shift",    nullptr      },
    { KeyCode::Super,    "Win",      "win",      "meta"       },
    { KeyCode::XButton1, "XButton1", "xbutton1", "mouse4"     },
    { KeyCode::XButton2, "XButton2", "xbutton2", "mouse5"     },
    { KeyCode::MButton,  "MButton",  "mbutton",  "mouse3"     },
    { KeyCode::RButton,  "RButton",  "rbutton",  "mouseright" },
    { KeyCode::LButton,  "LButton",  "lbutton",  "mouseleft"  },
    { KeyCode::CapsLock, "CapsLock", "capslock", "caps"       },
    { KeyCode::Tab,      "Tab",      "tab",      nullptr      },
    { KeyCode::Space,    "Space",    "space",    nullptr      },
    { KeyCode::Grave,    "`",        "`",        "tilde"      },
};

void readEnum(const JsonValue& obj, const char* key, std::string& dst,
              std::initializer_list<const char*> allowed) {
    if (!obj.has(key)) return;
    std::string v = toLowerAscii(trimAscii(obj.get(key).asString()));
    for (const char* opt : allowed) {
        if (v == opt) { dst = std::move(v); return; }
    }
}

} // namespace

std::string resolvePathUtf8(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return {};
    std::filesystem::path p = fsPathFromUtf8(pathUtf8);
    if (p.is_absolute() || (pathUtf8.size() >= 2 && pathUtf8[1] == ':') ||
        (pathUtf8.size() >= 2 && pathUtf8[0] == '\\' && pathUtf8[1] == '\\')) {
        return pathUtf8;
    }
    const std::string userDir = platform::getUserDataDirUtf8();
    std::filesystem::path userCandidate = (fsPathFromUtf8(userDir) / p).make_preferred();
    std::error_code ec;
    if (std::filesystem::exists(userCandidate, ec)) {
        return pathToUtf8(userCandidate);
    }
    const std::string resDir = platform::getResourceDirUtf8();
    if (!resDir.empty() && resDir != userDir) {
        std::filesystem::path resCandidate = (fsPathFromUtf8(resDir) / p).make_preferred();
        if (std::filesystem::exists(resCandidate, ec)) {
            return pathToUtf8(resCandidate);
        }
    }
    return pathToUtf8(userCandidate);
}

std::wstring resolvePathW(const std::string& pathUtf8) {
    return utf8ToWide(resolvePathUtf8(pathUtf8));
}

std::string vkToKeyName(int vk) {
    if (vk == KeyCode::LControl || vk == KeyCode::RControl) vk = KeyCode::Control;
    else if (vk == KeyCode::LAlt || vk == KeyCode::RAlt)    vk = KeyCode::Alt;
    else if (vk == KeyCode::LShift || vk == KeyCode::RShift) vk = KeyCode::Shift;
    else if (vk == KeyCode::RSuper)                         vk = KeyCode::Super;
    for (const auto& r : kSpecialKeys) {
        if (r.vk == vk) return r.name;
    }
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, static_cast<char>(vk));
    if (vk >= KeyCode::F1 && vk <= KeyCode::F12) return "F" + std::to_string(vk - KeyCode::F1 + 1);
    return "VK_" + std::to_string(vk);
}

int keyNameToVk(const std::string& raw) {
    std::string k = toLowerAscii(trimAscii(raw));
    if (k == "grave") return KeyCode::Grave;
    if (k == "opt" || k == "option") return KeyCode::Alt;
    if (k == "cmd" || k == "command" || k == "super") return KeyCode::Super;
    for (const auto& r : kSpecialKeys) {
        if (k == r.alias1 || (r.alias2 && k == r.alias2)) return r.vk;
    }
    if (k.size() == 1 && k[0] >= 'a' && k[0] <= 'z') return static_cast<int>(k[0] - 'a' + 'A');
    if (k.size() == 1 && k[0] >= '0' && k[0] <= '9') return static_cast<int>(k[0]);
    if (k.size() >= 2 && k[0] == 'f') {
        int n = std::atoi(k.c_str() + 1);
        if (n >= 1 && n <= 12) return KeyCode::F1 + (n - 1);
    }
    if (k.rfind("vk_", 0) == 0) {
        int n = std::atoi(k.c_str() + 3);
        if (n > 0 && n < 256) return n;
    }
    return 0;
}

std::string formatShortcut(const std::vector<int>& vks) {
    std::string out;
    for (size_t i = 0; i < vks.size(); ++i) {
        if (i > 0) out += "+";
        out += vkToKeyName(vks[i]);
    }
    return out.empty() ? "Ctrl" : out;
}

std::string getDefaultConfigPathUtf8() {
    auto p = (fsPathFromUtf8(platform::getUserDataDirUtf8()) / "config.json").make_preferred();
    return pathToUtf8(p);
}

std::wstring getDefaultConfigPath() {
    return utf8ToWide(getDefaultConfigPathUtf8());
}

bool loadConfigUtf8(const std::string& pathUtf8, AppConfig& cfg) {
    return loadConfig(utf8ToWide(pathUtf8), cfg);
}

bool saveConfigUtf8(const std::string& pathUtf8, const AppConfig& cfg) {
    return saveConfig(utf8ToWide(pathUtf8), cfg);
}

bool loadConfig(const std::wstring& path, AppConfig& cfg) {
    JsonValue root;
    if (!readJsonFileW(path, root) || !root.isObject()) return false;

    cfg.enabled = root.get("enabled").asBool(cfg.enabled);
    cfg.holdMs = std::clamp(root.get("hold_ms").asInt(cfg.holdMs), 50, 2000);
    readEnum(root, "prefetch_mode", cfg.prefetchMode, { "auto", "on", "off" });
    if (root.get("shortcut").isArray()) {
        std::vector<int> vks;
        for (const auto& item : root.get("shortcut").asArray()) {
            int vk = item.isString() ? keyNameToVk(item.asString())
                   : (item.isNumber() ? item.asInt() : 0);
            if (vk > 0 && vk < 256) vks.push_back(vk);
        }
        if (!vks.empty()) cfg.shortcutVks = std::move(vks);
    }

    cfg.paragraphTranslateEnabled = root.get("paragraph_translate_enabled").asBool(cfg.paragraphTranslateEnabled);
    auto readOptionalVkArray = [&](const char* key, std::vector<int>& dst) {
        if (!root.has(key) || !root.get(key).isArray()) return;
        std::vector<int> vks;
        for (const auto& item : root.get(key).asArray()) {
            int vk = item.isString() ? keyNameToVk(item.asString())
                   : (item.isNumber() ? item.asInt() : 0);
            if (vk > 0 && vk < 256) vks.push_back(vk);
        }
        dst = std::move(vks); // Empty array is valid and explicitly disables this trigger
    };
    readOptionalVkArray("paragraph_drag_trigger", cfg.paragraphDragVks);
    readOptionalVkArray("paragraph_shortcut", cfg.paragraphShortcutVks);

    cfg.theme = root.get("theme").asStringOr(cfg.theme);
    cfg.popupWidth = std::clamp(root.get("popup_width").asInt(cfg.popupWidth), 300, 600);
    cfg.popupMinHeight = std::clamp(root.get("popup_min_height").asInt(cfg.popupMinHeight), 72, 300);
    cfg.popupMaxHeight = std::clamp(root.get("popup_max_height").asInt(cfg.popupMaxHeight), 220, 720);
    cfg.autoDismissOnLeave = root.get("auto_dismiss_on_leave").asBool(cfg.autoDismissOnLeave);
    cfg.highlightPickedWord = root.get("highlight_picked_word").asBool(cfg.highlightPickedWord);
    cfg.autoReadOnHover = root.get("auto_read_on_hover").asBool(cfg.autoReadOnHover);
    cfg.ttsAccent = root.get("tts_accent").asStringOr(cfg.ttsAccent);
    cfg.ttsVoiceHint = root.get("tts_voice_hint").asStringOr(cfg.ttsVoiceHint);
    cfg.uiLanguage = root.get("ui_language").asStringOr(cfg.uiLanguage);
    cfg.targetLanguage = root.get("target_language").asStringOr(cfg.targetLanguage);
    // Legacy config.json without onboarding_completed -> don't interrupt existing users
    cfg.onboardingCompleted = root.get("onboarding_completed").asBool(true);
    cfg.onboardingStep = std::clamp(root.get("onboarding_step").asInt(0), 0, 3);
    cfg.useSystemDictionary = root.get("use_system_dictionary").asBool(cfg.useSystemDictionary);
    readEnum(root, "trackpad_lookup_gesture", cfg.trackpadLookupGesture, { "quicklook", "force_click", "off" });
    cfg.launchAtStartup = root.get("launch_at_startup").asBool(cfg.launchAtStartup);
    cfg.startMinimized = root.get("start_minimized").asBool(cfg.startMinimized);
    cfg.historyEnabled = root.get("history_enabled").asBool(true);

    if (root.get("source_languages").isArray()) {
        std::vector<std::string> srcs;
        for (const auto& item : root.get("source_languages").asArray()) {
            if (!item.isString()) continue;
            std::string norm = normalizeSourceLanguageCode(item.asString());
            if (!norm.empty() && std::find(srcs.begin(), srcs.end(), norm) == srcs.end()) {
                srcs.push_back(std::move(norm));
            }
        }
        if (!srcs.empty()) cfg.sourceLanguages = std::move(srcs);
    }

    if (root.get("dictionaries").isArray()) {
        std::vector<std::string> dicts;
        for (const auto& d : root.get("dictionaries").asArray()) {
            if (d.isString() && !d.asString().empty()) dicts.push_back(d.asString());
        }
        cfg.dictionaries = std::move(dicts);
    }

    if (root.get("ai").isObject()) {
        const auto& ai = root.get("ai");
        auto& dst = cfg.ai;
        dst.enabled = ai.get("enabled").asBool(dst.enabled);
        dst.mode = ai.get("mode").asStringOr(dst.mode);
        dst.visionEnabled = ai.get("vision_enabled").asBool(dst.visionEnabled);
        dst.activeVisionModelId = ai.get("active_vision_model_id").asStringOr(dst.activeVisionModelId);
        dst.activeTranslateModelId = ai.get("active_translate_model_id").asStringOr(dst.activeTranslateModelId);
        dst.translateIsDedicatedMt = ai.get("translate_is_dedicated_mt").asBool(dst.translateIsDedicatedMt);
        dst.endpoint = ai.get("endpoint").asStringOr(dst.endpoint);
        dst.model = ai.get("model").asStringOr(dst.model);
        dst.apiKey = ai.get("api_key").asStringOr(dst.apiKey);
        dst.translateEndpoint = ai.get("translate_endpoint").asStringOr(dst.translateEndpoint);
        dst.translateModel = ai.get("translate_model").asStringOr(dst.translateModel);
        dst.translateApiKey = ai.get("translate_api_key").asStringOr(dst.translateApiKey);

        bool hasExtFields = ai.has("external_endpoint") || ai.has("external_model");
        dst.externalEndpoint = ai.get("external_endpoint").asStringOr(dst.externalEndpoint);
        dst.externalModel = ai.get("external_model").asStringOr(dst.externalModel);
        dst.externalApiKey = ai.get("external_api_key").asStringOr(dst.externalApiKey);
        dst.externalTranslateEndpoint = ai.get("external_translate_endpoint").asStringOr(dst.externalTranslateEndpoint);
        dst.externalTranslateModel = ai.get("external_translate_model").asStringOr(dst.externalTranslateModel);
        dst.externalTranslateApiKey = ai.get("external_translate_api_key").asStringOr(dst.externalTranslateApiKey);
        dst.externalVisionEnabled = ai.has("external_vision_enabled")
            ? ai.get("external_vision_enabled").asBool(dst.externalVisionEnabled)
            : dst.visionEnabled;

        dst.cloudEndpoint = ai.get("cloud_endpoint").asStringOr(dst.cloudEndpoint);
        dst.cloudModel = ai.get("cloud_model").asStringOr(dst.cloudModel);
        dst.cloudApiKey = ai.get("cloud_api_key").asStringOr(dst.cloudApiKey);
        dst.cloudVisionEnabled = ai.get("cloud_vision_enabled").asBool(dst.cloudVisionEnabled);
        dst.hfMirrorUrl = ai.get("hf_mirror_url").asStringOr(dst.hfMirrorUrl);
        dst.hfToken = ai.get("hf_token").asStringOr(dst.hfToken);
        dst.timeoutMs = std::clamp(ai.get("timeout_ms").asInt(dst.timeoutMs), 2000, 60000);

        if (ai.get("managed_llama").isObject()) {
            const auto& ml = ai.get("managed_llama");
            auto& m = dst.managedLlama;
            m.autoStart = ml.get("auto_start").asBool(m.autoStart);
            m.serverExe = ml.get("server_exe").asStringOr(m.serverExe);
            m.modelPath = ml.get("model_path").asStringOr(m.modelPath);
            m.mmprojPath = ml.get("mmproj_path").asStringOr(m.mmprojPath);
            m.modelAlias = ml.get("model_alias").asStringOr(m.modelAlias);
            m.port = ml.get("port").asInt(m.port);
            m.gpuLayers = ml.get("gpu_layers").asInt(m.gpuLayers);
            m.ctxSize = ml.get("ctx_size").asInt(m.ctxSize);
            readEnum(ml, "accel_mode", m.accelMode, { "auto", "gpu", "npu", "cpu" });
            m.accelDevice = trimAscii(ml.get("accel_device").asStringOr(m.accelDevice));
            readEnum(ml, "flash_attn", m.flashAttn, { "auto", "on", "off" });
            m.cpuThreads = std::clamp(ml.get("cpu_threads").asInt(m.cpuThreads), 0, 256);
            m.translateAutoStart = ml.get("translate_auto_start").asBool(m.translateAutoStart);
            m.translateModelPath = ml.get("translate_model_path").asStringOr(m.translateModelPath);
            m.translateModelAlias = ml.get("translate_model_alias").asStringOr(m.translateModelAlias);
            m.translatePort = ml.get("translate_port").asInt(m.translatePort);
            m.translateGpuLayers = ml.get("translate_gpu_layers").asInt(m.translateGpuLayers);
            m.translateCtxSize = ml.get("translate_ctx_size").asInt(m.translateCtxSize);
        }

        if (ai.has("provider")) {
            std::string p = toLowerAscii(trimAscii(ai.get("provider").asString()));
            if (p == "openai_api") p = "cloud_api";
            else if (p == "ollama" || p == "lmstudio" || p == "lm_studio") p = "external_local";
            if (p == "builtin_local" || p == "external_local" || p == "cloud_api" || p == "off") {
                dst.provider = std::move(p);
            }
        } else if (!dst.enabled || dst.mode == "off") {
            dst.provider = "off";
        } else if (dst.mode == "openai_api") {
            dst.provider = "cloud_api";
        } else if (!dst.managedLlama.autoStart) {
            dst.provider = "external_local";
            if (!hasExtFields) {
                if (!dst.endpoint.empty()) dst.externalEndpoint = dst.endpoint;
                if (!dst.model.empty()) dst.externalModel = dst.model;
                if (!dst.apiKey.empty()) dst.externalApiKey = dst.apiKey;
                if (dst.mode == "local_split") {
                    dst.externalTranslateEndpoint = dst.translateEndpoint;
                    dst.externalTranslateModel = dst.translateModel;
                    dst.externalTranslateApiKey = dst.translateApiKey;
                }
            }
        } else {
            dst.provider = "builtin_local";
        }
    }

    return true;
}

bool saveConfig(const std::wstring& path, const AppConfig& cfg) {
    JsonValue root = JsonValue::object();
    root["enabled"] = cfg.enabled;

    JsonValue shortcut = JsonValue::array();
    for (int vk : cfg.shortcutVks) shortcut.push_back(vkToKeyName(vk));
    root["shortcut"] = std::move(shortcut);
    root["hold_ms"] = cfg.holdMs;
    root["prefetch_mode"] = cfg.prefetchMode;

    root["paragraph_translate_enabled"] = cfg.paragraphTranslateEnabled;
    JsonValue paraDrag = JsonValue::array();
    for (int vk : cfg.paragraphDragVks) paraDrag.push_back(vkToKeyName(vk));
    root["paragraph_drag_trigger"] = std::move(paraDrag);
    JsonValue paraShortcut = JsonValue::array();
    for (int vk : cfg.paragraphShortcutVks) paraShortcut.push_back(vkToKeyName(vk));
    root["paragraph_shortcut"] = std::move(paraShortcut);

    root["theme"] = cfg.theme;
    root["popup_width"] = cfg.popupWidth;
    root["popup_min_height"] = cfg.popupMinHeight;
    root["popup_max_height"] = cfg.popupMaxHeight;
    root["auto_dismiss_on_leave"] = cfg.autoDismissOnLeave;
    root["highlight_picked_word"] = cfg.highlightPickedWord;

    root["auto_read_on_hover"] = cfg.autoReadOnHover;
    root["tts_accent"] = cfg.ttsAccent;
    root["tts_voice_hint"] = cfg.ttsVoiceHint;
    root["ui_language"] = cfg.uiLanguage;
    root["target_language"] = cfg.targetLanguage;
    root["onboarding_completed"] = cfg.onboardingCompleted;
    root["onboarding_step"] = cfg.onboardingCompleted ? 0 : std::clamp(cfg.onboardingStep, 0, 3);
    root["use_system_dictionary"] = cfg.useSystemDictionary;
    root["trackpad_lookup_gesture"] = cfg.trackpadLookupGesture;
    root["launch_at_startup"] = cfg.launchAtStartup;
    root["start_minimized"] = cfg.startMinimized;
    root["history_enabled"] = cfg.historyEnabled;

    JsonValue srcLangs = JsonValue::array();
    for (const auto& sl : cfg.sourceLanguages) if (!sl.empty()) srcLangs.push_back(sl);
    root["source_languages"] = std::move(srcLangs);

    JsonValue dicts = JsonValue::array();
    for (const auto& d : cfg.dictionaries) dicts.push_back(d);
    root["dictionaries"] = std::move(dicts);

    const auto& src = cfg.ai;
    JsonValue ai = JsonValue::object();
    ai["enabled"] = src.enabled;
    ai["provider"] = aiProviderToString(src.effectiveProvider());
    ai["mode"] = src.mode;
    ai["vision_enabled"] = src.visionEnabled;
    ai["active_vision_model_id"] = src.activeVisionModelId;
    ai["active_translate_model_id"] = src.activeTranslateModelId;
    ai["translate_is_dedicated_mt"] = src.translateIsDedicatedMt;
    ai["endpoint"] = src.endpoint;
    ai["model"] = src.model;
    ai["api_key"] = src.apiKey;
    ai["translate_endpoint"] = src.translateEndpoint;
    ai["translate_model"] = src.translateModel;
    ai["translate_api_key"] = src.translateApiKey;
    ai["external_endpoint"] = src.externalEndpoint;
    ai["external_model"] = src.externalModel;
    ai["external_api_key"] = src.externalApiKey;
    ai["external_translate_endpoint"] = src.externalTranslateEndpoint;
    ai["external_translate_model"] = src.externalTranslateModel;
    ai["external_translate_api_key"] = src.externalTranslateApiKey;
    ai["external_vision_enabled"] = src.externalVisionEnabled;
    ai["cloud_endpoint"] = src.cloudEndpoint;
    ai["cloud_model"] = src.cloudModel;
    ai["cloud_api_key"] = src.cloudApiKey;
    ai["cloud_vision_enabled"] = src.cloudVisionEnabled;
    ai["hf_mirror_url"] = src.hfMirrorUrl;
    ai["hf_token"] = src.hfToken;
    ai["timeout_ms"] = src.timeoutMs;

    const auto& m = src.managedLlama;
    JsonValue ml = JsonValue::object();
    ml["auto_start"] = m.autoStart;
    ml["server_exe"] = m.serverExe;
    ml["model_path"] = m.modelPath;
    ml["mmproj_path"] = m.mmprojPath;
    ml["model_alias"] = m.modelAlias;
    ml["port"] = m.port;
    ml["gpu_layers"] = m.gpuLayers;
    ml["ctx_size"] = m.ctxSize;
    ml["accel_mode"] = m.accelMode;
    ml["accel_device"] = m.accelDevice;
    ml["flash_attn"] = m.flashAttn;
    ml["cpu_threads"] = m.cpuThreads;
    ml["translate_auto_start"] = m.translateAutoStart;
    ml["translate_model_path"] = m.translateModelPath;
    ml["translate_model_alias"] = m.translateModelAlias;
    ml["translate_port"] = m.translatePort;
    ml["translate_gpu_layers"] = m.translateGpuLayers;
    ml["translate_ctx_size"] = m.translateCtxSize;
    ai["managed_llama"] = std::move(ml);
    root["ai"] = std::move(ai);

    return writeJsonFileW(path, root, 2);
}

} // namespace hoverdict
