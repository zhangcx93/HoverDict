#include "common/config.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/utf8.h"

#include <windows.h>
#include <fstream>
#include <sstream>

namespace hoverdict {

std::string vkToKeyName(int vk) {
    switch (vk) {
        case VK_CONTROL:
        case VK_LCONTROL:
        case VK_RCONTROL: return "Ctrl";
        case VK_MENU:
        case VK_LMENU:
        case VK_RMENU:    return "Alt";
        case VK_SHIFT:
        case VK_LSHIFT:
        case VK_RSHIFT:   return "Shift";
        case VK_LWIN:
        case VK_RWIN:     return "Win";
        case VK_XBUTTON1: return "XButton1";
        case VK_XBUTTON2: return "XButton2";
        case VK_MBUTTON:  return "MButton";
        case VK_CAPITAL:  return "CapsLock";
        case VK_TAB:      return "Tab";
        case VK_SPACE:    return "Space";
        case VK_OEM_3:    return "`";
        default: break;
    }
    if (vk >= 'A' && vk <= 'Z') return std::string(1, static_cast<char>(vk));
    if (vk >= '0' && vk <= '9') return std::string(1, static_cast<char>(vk));
    if (vk >= VK_F1 && vk <= VK_F12) return "F" + std::to_string(vk - VK_F1 + 1);
    return "VK_" + std::to_string(vk);
}

int keyNameToVk(const std::string& raw) {
    std::string k = toLowerAscii(trimAscii(raw));
    if (k == "ctrl" || k == "control") return VK_CONTROL;
    if (k == "alt" || k == "menu")     return VK_MENU;
    if (k == "shift")                  return VK_SHIFT;
    if (k == "win" || k == "meta")     return VK_LWIN;
    if (k == "xbutton1" || k == "mouse4") return VK_XBUTTON1;
    if (k == "xbutton2" || k == "mouse5") return VK_XBUTTON2;
    if (k == "mbutton" || k == "mouse3")  return VK_MBUTTON;
    if (k == "capslock" || k == "caps")   return VK_CAPITAL;
    if (k == "tab")   return VK_TAB;
    if (k == "space") return VK_SPACE;
    if (k == "`" || k == "tilde" || k == "grave") return VK_OEM_3;
    if (k.size() == 1 && k[0] >= 'a' && k[0] <= 'z') return static_cast<int>(k[0] - 'a' + 'A');
    if (k.size() == 1 && k[0] >= '0' && k[0] <= '9') return static_cast<int>(k[0]);
    if (k.size() >= 2 && k[0] == 'f') {
        int n = std::atoi(k.c_str() + 1);
        if (n >= 1 && n <= 12) return VK_F1 + (n - 1);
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

std::wstring getDefaultConfigPath() {
    std::wstring exeDir = utf8ToWide(getExeDirUtf8());
    return exeDir + L"\\config.json";
}

bool loadConfig(const std::wstring& path, AppConfig& cfg) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    JsonValue root;
    if (!JsonValue::parse(ss.str(), root) || !root.isObject()) return false;

    if (root.has("enabled")) cfg.enabled = root.get("enabled").asBool(cfg.enabled);
    if (root.has("hold_ms")) {
        int ms = root.get("hold_ms").asInt(cfg.holdMs);
        cfg.holdMs = (ms < 50) ? 50 : (ms > 2000 ? 2000 : ms);
    }
    if (root.has("prefetch_mode")) {
        std::string pm = toLowerAscii(trimAscii(root.get("prefetch_mode").asString()));
        if (pm == "auto" || pm == "on" || pm == "off") cfg.prefetchMode = pm;
    }
    if (root.has("shortcut") && root.get("shortcut").isArray()) {
        std::vector<int> vks;
        for (const auto& item : root.get("shortcut").asArray()) {
            if (item.isString()) {
                int vk = keyNameToVk(item.asString());
                if (vk != 0) vks.push_back(vk);
            } else if (item.isNumber()) {
                int vk = item.asInt();
                if (vk > 0 && vk < 256) vks.push_back(vk);
            }
        }
        if (!vks.empty()) cfg.shortcutVks = std::move(vks);
    }

    cfg.theme = root.get("theme").asStringOr(cfg.theme);
    cfg.popupWidth = std::max(300, std::min(600, root.get("popup_width").asInt(cfg.popupWidth)));
    cfg.popupMinHeight = std::max(72, std::min(300, root.get("popup_min_height").asInt(cfg.popupMinHeight)));
    cfg.popupMaxHeight = std::max(220, std::min(720, root.get("popup_max_height").asInt(cfg.popupMaxHeight)));
    if (root.has("auto_dismiss_on_leave")) {
        cfg.autoDismissOnLeave = root.get("auto_dismiss_on_leave").asBool(cfg.autoDismissOnLeave);
    }
    if (root.has("highlight_picked_word")) {
        cfg.highlightPickedWord = root.get("highlight_picked_word").asBool(cfg.highlightPickedWord);
    }

    if (root.has("auto_read_on_hover")) cfg.autoReadOnHover = root.get("auto_read_on_hover").asBool(cfg.autoReadOnHover);
    cfg.ttsMode = root.get("tts_mode").asStringOr(cfg.ttsMode);
    cfg.ttsAccent = root.get("tts_accent").asStringOr(cfg.ttsAccent);
    cfg.ttsVoiceHint = root.get("tts_voice_hint").asStringOr(cfg.ttsVoiceHint);
    cfg.uiLanguage = root.get("ui_language").asStringOr(cfg.uiLanguage);
    cfg.targetLanguage = root.get("target_language").asStringOr(cfg.targetLanguage);
    if (root.has("onboarding_completed")) {
        cfg.onboardingCompleted = root.get("onboarding_completed").asBool(true);
    } else {
        // Existing legacy config.json without onboarding_completed -> don't interrupt existing users
        cfg.onboardingCompleted = true;
    }
    if (root.has("launch_at_startup")) {
        cfg.launchAtStartup = root.get("launch_at_startup").asBool(cfg.launchAtStartup);
    }
    if (root.has("start_minimized")) {
        cfg.startMinimized = root.get("start_minimized").asBool(cfg.startMinimized);
    }

    if (root.has("source_languages") && root.get("source_languages").isArray()) {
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

    if (root.has("dictionaries") && root.get("dictionaries").isArray()) {
        std::vector<std::string> dicts;
        for (const auto& d : root.get("dictionaries").asArray()) {
            if (d.isString() && !d.asString().empty()) dicts.push_back(d.asString());
        }
        cfg.dictionaries = std::move(dicts);
    }

    if (root.has("ai") && root.get("ai").isObject()) {
        const auto& ai = root.get("ai");
        if (ai.has("enabled")) cfg.ai.enabled = ai.get("enabled").asBool(cfg.ai.enabled);
        cfg.ai.mode = ai.get("mode").asStringOr(cfg.ai.mode);
        if (ai.has("vision_enabled")) cfg.ai.visionEnabled = ai.get("vision_enabled").asBool(cfg.ai.visionEnabled);
        cfg.ai.activeVisionModelId = ai.get("active_vision_model_id").asStringOr(cfg.ai.activeVisionModelId);
        cfg.ai.activeTranslateModelId = ai.get("active_translate_model_id").asStringOr(cfg.ai.activeTranslateModelId);
        if (ai.has("translate_is_dedicated_mt")) {
            cfg.ai.translateIsDedicatedMt = ai.get("translate_is_dedicated_mt").asBool(cfg.ai.translateIsDedicatedMt);
        }
        cfg.ai.endpoint = ai.get("endpoint").asStringOr(cfg.ai.endpoint);
        cfg.ai.model = ai.get("model").asStringOr(cfg.ai.model);
        cfg.ai.apiKey = ai.get("api_key").asStringOr(cfg.ai.apiKey);

        cfg.ai.translateEndpoint = ai.get("translate_endpoint").asStringOr(cfg.ai.translateEndpoint);
        cfg.ai.translateModel = ai.get("translate_model").asStringOr(cfg.ai.translateModel);
        cfg.ai.translateApiKey = ai.get("translate_api_key").asStringOr(cfg.ai.translateApiKey);

        bool hasExtFields = ai.has("external_endpoint") || ai.has("external_model");
        cfg.ai.externalEndpoint = ai.get("external_endpoint").asStringOr(cfg.ai.externalEndpoint);
        cfg.ai.externalModel = ai.get("external_model").asStringOr(cfg.ai.externalModel);
        cfg.ai.externalApiKey = ai.get("external_api_key").asStringOr(cfg.ai.externalApiKey);
        cfg.ai.externalTranslateEndpoint = ai.get("external_translate_endpoint").asStringOr(cfg.ai.externalTranslateEndpoint);
        cfg.ai.externalTranslateModel = ai.get("external_translate_model").asStringOr(cfg.ai.externalTranslateModel);
        cfg.ai.externalTranslateApiKey = ai.get("external_translate_api_key").asStringOr(cfg.ai.externalTranslateApiKey);
        if (ai.has("external_vision_enabled")) {
            cfg.ai.externalVisionEnabled = ai.get("external_vision_enabled").asBool(cfg.ai.externalVisionEnabled);
        } else {
            cfg.ai.externalVisionEnabled = cfg.ai.visionEnabled;
        }

        cfg.ai.cloudEndpoint = ai.get("cloud_endpoint").asStringOr(cfg.ai.cloudEndpoint);
        cfg.ai.cloudModel = ai.get("cloud_model").asStringOr(cfg.ai.cloudModel);
        cfg.ai.cloudApiKey = ai.get("cloud_api_key").asStringOr(cfg.ai.cloudApiKey);
        if (ai.has("cloud_vision_enabled")) {
            cfg.ai.cloudVisionEnabled = ai.get("cloud_vision_enabled").asBool(cfg.ai.cloudVisionEnabled);
        }
        cfg.ai.hfMirrorUrl = ai.get("hf_mirror_url").asStringOr(cfg.ai.hfMirrorUrl);
        cfg.ai.hfToken = ai.get("hf_token").asStringOr(cfg.ai.hfToken);
        cfg.ai.timeoutMs = std::max(2000, std::min(60000, ai.get("timeout_ms").asInt(cfg.ai.timeoutMs)));

        if (ai.has("managed_llama") && ai.get("managed_llama").isObject()) {
            const auto& ml = ai.get("managed_llama");
            if (ml.has("auto_start")) cfg.ai.managedLlama.autoStart = ml.get("auto_start").asBool(false);
            cfg.ai.managedLlama.serverExe = ml.get("server_exe").asStringOr(cfg.ai.managedLlama.serverExe);
            cfg.ai.managedLlama.modelPath = ml.get("model_path").asStringOr(cfg.ai.managedLlama.modelPath);
            cfg.ai.managedLlama.mmprojPath = ml.get("mmproj_path").asStringOr(cfg.ai.managedLlama.mmprojPath);
            cfg.ai.managedLlama.modelAlias = ml.get("model_alias").asStringOr(cfg.ai.managedLlama.modelAlias);
            cfg.ai.managedLlama.port = ml.get("port").asInt(cfg.ai.managedLlama.port);
            cfg.ai.managedLlama.gpuLayers = ml.get("gpu_layers").asInt(cfg.ai.managedLlama.gpuLayers);
            cfg.ai.managedLlama.ctxSize = ml.get("ctx_size").asInt(cfg.ai.managedLlama.ctxSize);

            if (ml.has("accel_mode")) {
                std::string am = toLowerAscii(trimAscii(ml.get("accel_mode").asString()));
                if (am == "auto" || am == "gpu" || am == "npu" || am == "cpu") {
                    cfg.ai.managedLlama.accelMode = am;
                }
            }
            cfg.ai.managedLlama.accelDevice = trimAscii(ml.get("accel_device").asStringOr(cfg.ai.managedLlama.accelDevice));
            if (ml.has("flash_attn")) {
                std::string fa = toLowerAscii(trimAscii(ml.get("flash_attn").asString()));
                if (fa == "auto" || fa == "on" || fa == "off") {
                    cfg.ai.managedLlama.flashAttn = fa;
                }
            }
            if (ml.has("cpu_threads")) {
                cfg.ai.managedLlama.cpuThreads = std::max(0, std::min(256, ml.get("cpu_threads").asInt(0)));
            }

            if (ml.has("translate_auto_start")) {
                cfg.ai.managedLlama.translateAutoStart = ml.get("translate_auto_start").asBool(false);
            }
            cfg.ai.managedLlama.translateModelPath = ml.get("translate_model_path").asStringOr(cfg.ai.managedLlama.translateModelPath);
            cfg.ai.managedLlama.translateModelAlias = ml.get("translate_model_alias").asStringOr(cfg.ai.managedLlama.translateModelAlias);
            cfg.ai.managedLlama.translatePort = ml.get("translate_port").asInt(cfg.ai.managedLlama.translatePort);
            cfg.ai.managedLlama.translateGpuLayers = ml.get("translate_gpu_layers").asInt(cfg.ai.managedLlama.translateGpuLayers);
            cfg.ai.managedLlama.translateCtxSize = ml.get("translate_ctx_size").asInt(cfg.ai.managedLlama.translateCtxSize);
        }

        // Resolve explicit mutually-exclusive provider (with clean migration from legacy config.json)
        if (ai.has("provider")) {
            std::string p = toLowerAscii(trimAscii(ai.get("provider").asString()));
            if (p == "builtin_local" || p == "external_local" || p == "cloud_api" || p == "off") {
                cfg.ai.provider = p;
            } else if (p == "openai_api") {
                cfg.ai.provider = "cloud_api";
            }
        } else {
            if (!cfg.ai.enabled || cfg.ai.mode == "off") {
                cfg.ai.provider = "off";
            } else if (cfg.ai.mode == "openai_api") {
                cfg.ai.provider = "cloud_api";
            } else if (!cfg.ai.managedLlama.autoStart) {
                cfg.ai.provider = "external_local";
                if (!hasExtFields) {
                    if (!cfg.ai.endpoint.empty()) cfg.ai.externalEndpoint = cfg.ai.endpoint;
                    if (!cfg.ai.model.empty()) cfg.ai.externalModel = cfg.ai.model;
                    if (!cfg.ai.apiKey.empty()) cfg.ai.externalApiKey = cfg.ai.apiKey;
                    if (cfg.ai.mode == "local_split") {
                        cfg.ai.externalTranslateEndpoint = cfg.ai.translateEndpoint;
                        cfg.ai.externalTranslateModel = cfg.ai.translateModel;
                        cfg.ai.externalTranslateApiKey = cfg.ai.translateApiKey;
                    }
                }
            } else {
                cfg.ai.provider = "builtin_local";
            }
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

    root["theme"] = cfg.theme;
    root["popup_width"] = cfg.popupWidth;
    root["popup_min_height"] = cfg.popupMinHeight;
    root["popup_max_height"] = cfg.popupMaxHeight;
    root["auto_dismiss_on_leave"] = cfg.autoDismissOnLeave;
    root["highlight_picked_word"] = cfg.highlightPickedWord;

    root["auto_read_on_hover"] = cfg.autoReadOnHover;
    root["tts_mode"] = cfg.ttsMode;
    root["tts_accent"] = cfg.ttsAccent;
    root["tts_voice_hint"] = cfg.ttsVoiceHint;
    root["ui_language"] = cfg.uiLanguage;
    root["target_language"] = cfg.targetLanguage;
    root["onboarding_completed"] = cfg.onboardingCompleted;
    root["launch_at_startup"] = cfg.launchAtStartup;
    root["start_minimized"] = cfg.startMinimized;

    JsonValue srcLangs = JsonValue::array();
    for (const auto& sl : cfg.sourceLanguages) {
        if (!sl.empty()) srcLangs.push_back(sl);
    }
    root["source_languages"] = std::move(srcLangs);

    JsonValue dicts = JsonValue::array();
    for (const auto& d : cfg.dictionaries) dicts.push_back(d);
    root["dictionaries"] = std::move(dicts);

    JsonValue ai = JsonValue::object();
    ai["enabled"] = cfg.ai.enabled;
    ai["provider"] = aiProviderToString(cfg.ai.effectiveProvider());
    ai["mode"] = cfg.ai.mode;
    ai["vision_enabled"] = cfg.ai.visionEnabled;
    ai["active_vision_model_id"] = cfg.ai.activeVisionModelId;
    ai["active_translate_model_id"] = cfg.ai.activeTranslateModelId;
    ai["translate_is_dedicated_mt"] = cfg.ai.translateIsDedicatedMt;
    ai["endpoint"] = cfg.ai.endpoint;
    ai["model"] = cfg.ai.model;
    ai["api_key"] = cfg.ai.apiKey;
    ai["translate_endpoint"] = cfg.ai.translateEndpoint;
    ai["translate_model"] = cfg.ai.translateModel;
    ai["translate_api_key"] = cfg.ai.translateApiKey;
    ai["external_endpoint"] = cfg.ai.externalEndpoint;
    ai["external_model"] = cfg.ai.externalModel;
    ai["external_api_key"] = cfg.ai.externalApiKey;
    ai["external_translate_endpoint"] = cfg.ai.externalTranslateEndpoint;
    ai["external_translate_model"] = cfg.ai.externalTranslateModel;
    ai["external_translate_api_key"] = cfg.ai.externalTranslateApiKey;
    ai["external_vision_enabled"] = cfg.ai.externalVisionEnabled;
    ai["cloud_endpoint"] = cfg.ai.cloudEndpoint;
    ai["cloud_model"] = cfg.ai.cloudModel;
    ai["cloud_api_key"] = cfg.ai.cloudApiKey;
    ai["cloud_vision_enabled"] = cfg.ai.cloudVisionEnabled;
    ai["hf_mirror_url"] = cfg.ai.hfMirrorUrl;
    ai["hf_token"] = cfg.ai.hfToken;
    ai["timeout_ms"] = cfg.ai.timeoutMs;

    JsonValue ml = JsonValue::object();
    ml["auto_start"] = cfg.ai.managedLlama.autoStart;
    ml["server_exe"] = cfg.ai.managedLlama.serverExe;
    ml["model_path"] = cfg.ai.managedLlama.modelPath;
    ml["mmproj_path"] = cfg.ai.managedLlama.mmprojPath;
    ml["model_alias"] = cfg.ai.managedLlama.modelAlias;
    ml["port"] = cfg.ai.managedLlama.port;
    ml["gpu_layers"] = cfg.ai.managedLlama.gpuLayers;
    ml["ctx_size"] = cfg.ai.managedLlama.ctxSize;
    ml["accel_mode"] = cfg.ai.managedLlama.accelMode;
    ml["accel_device"] = cfg.ai.managedLlama.accelDevice;
    ml["flash_attn"] = cfg.ai.managedLlama.flashAttn;
    ml["cpu_threads"] = cfg.ai.managedLlama.cpuThreads;
    ml["translate_auto_start"] = cfg.ai.managedLlama.translateAutoStart;
    ml["translate_model_path"] = cfg.ai.managedLlama.translateModelPath;
    ml["translate_model_alias"] = cfg.ai.managedLlama.translateModelAlias;
    ml["translate_port"] = cfg.ai.managedLlama.translatePort;
    ml["translate_gpu_layers"] = cfg.ai.managedLlama.translateGpuLayers;
    ml["translate_ctx_size"] = cfg.ai.managedLlama.translateCtxSize;
    ai["managed_llama"] = std::move(ml);

    root["ai"] = std::move(ai);

    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    std::string text = root.dump(2) + "\n";
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    return f.good();
}

} // namespace hoverdict
