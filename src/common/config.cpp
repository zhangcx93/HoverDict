#include "common/config.h"
#include "audio/tts_voices.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/key_codes.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>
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

struct ConfigLoader {
    const JsonValue& j;
    void field(const char* k, bool& v) const { v = j.get(k).asBool(v); }
    void field(const char* k, int& v) const { v = j.get(k).asInt(v); }
    void field(const char* k, int& v, int lo, int hi) const { v = std::clamp(j.get(k).asInt(v), lo, hi); }
    void field(const char* k, double& v, double lo, double hi) const {
        if (!j.has(k)) return;
        const double raw = std::clamp(j.get(k).asDouble(v), lo, hi);
        v = std::round(raw * 100.0) / 100.0;
    }
    void field(const char* k, std::string& v) const { v = j.get(k).asStringOr(v); }
    void enumField(const char* k, std::string& v, std::initializer_list<const char*> opts) const { readEnum(j, k, v, opts); }
};

struct ConfigSaver {
    JsonValue& j;
    template <typename T> void field(const char* k, const T& v) const { j[k] = v; }
    void field(const char* k, int v, int, int) const { j[k] = v; }
    void field(const char* k, double v, double, double) const { j[k] = std::round(v * 100.0) / 100.0; }
    void enumField(const char* k, const std::string& v, std::initializer_list<const char*>) const { j[k] = v; }
};

template <typename Cfg, typename F>
void visitAppScalarFields(Cfg& c, const F& f) {
    f.field("enabled", c.enabled);
    f.field("hold_ms", c.holdMs, 50, 2000);
    f.enumField("prefetch_mode", c.prefetchMode, { "auto", "on", "off" });
    f.field("paragraph_translate_enabled", c.paragraphTranslateEnabled);
    f.field("theme", c.theme);
    f.field("popup_width", c.popupWidth, 300, 600);
    f.field("popup_min_height", c.popupMinHeight, 72, 300);
    f.field("popup_max_height", c.popupMaxHeight, 220, 720);
    f.field("auto_dismiss_on_leave", c.autoDismissOnLeave);
    f.field("highlight_picked_word", c.highlightPickedWord);
    f.field("auto_read_on_hover", c.autoReadOnHover);
    f.field("tts_accent", c.ttsAccent);
    f.field("tts_voice_hint", c.ttsVoiceHint);
    f.field("tts_system_voice_win", c.ttsSystemVoiceWin);
    f.field("tts_system_voice_mac", c.ttsSystemVoiceMac);
    f.field("tts_system_speed", c.ttsSystemSpeed, 0.5, 2.0);
    f.field("tts_system_pitch", c.ttsSystemPitch, 0.5, 2.0);
    f.enumField("tts_provider", c.ttsProvider, { "system", "cloud" });
    f.field("tts_cloud_endpoint", c.ttsCloudEndpoint);
    f.field("tts_cloud_model", c.ttsCloudModel);
    f.field("tts_cloud_api_key", c.ttsCloudApiKey);
    f.field("tts_cloud_voice", c.ttsCloudVoice);
    f.field("ui_language", c.uiLanguage);
    f.field("target_language", c.targetLanguage);
    f.enumField("dict_match_mode", c.dictMatchMode, { "first", "all" });
    f.field("use_system_dictionary", c.useSystemDictionary);
    f.enumField("trackpad_lookup_gesture", c.trackpadLookupGesture, { "quicklook", "three_finger_tap", "force_click", "off" });
    f.field("launch_at_startup", c.launchAtStartup);
    f.field("start_minimized", c.startMinimized);
    f.field("run_as_admin", c.runAsAdmin);
    f.field("auto_check_updates", c.autoCheckUpdates);
    f.enumField("caption_source", c.captionSource, { "system", "mic", "both" });
    f.enumField("caption_display_mode", c.captionDisplayMode, { "orig", "trans", "bilingual" });
    f.field("caption_font_size", c.captionFontSize, 13, 34);
    f.field("caption_pos_x", c.captionPosX, -100000, 100000);
    f.field("caption_pos_y", c.captionPosY, -100000, 100000);
    f.field("caption_width", c.captionWidth, 360, 1600);
    f.field("caption_height", c.captionHeight, 84, 680);
    f.field("caption_transparent", c.captionTransparent);
    f.field("caption_always_on_top", c.captionAlwaysOnTop);
    f.enumField("caption_trans_font_color", c.captionTransFontColor, { "white", "yellow", "cyan", "green" });
    f.enumField("caption_trans_bg_style", c.captionTransBgStyle, { "outline", "pill", "shadow" });
    f.field("caption_use_live_translate", c.captionUseLiveTranslate);
}

template <typename Ai, typename F>
void visitAiScalarFields(Ai& a, const F& f) {
    f.field("enabled", a.enabled);
    f.field("mode", a.mode);
    f.field("vision_enabled", a.visionEnabled);
    f.field("active_vision_model_id", a.activeVisionModelId);
    f.field("active_translate_model_id", a.activeTranslateModelId);
    f.field("active_speech_model_id", a.activeSpeechModelId);
    f.field("active_tts_model_id", a.activeTtsModelId);
    f.field("translate_is_dedicated_mt", a.translateIsDedicatedMt);
    f.field("endpoint", a.endpoint);
    f.field("model", a.model);
    f.field("api_key", a.apiKey);
    f.field("translate_endpoint", a.translateEndpoint);
    f.field("translate_model", a.translateModel);
    f.field("translate_api_key", a.translateApiKey);
    f.field("external_endpoint", a.externalEndpoint);
    f.field("external_model", a.externalModel);
    f.field("external_api_key", a.externalApiKey);
    f.field("external_translate_endpoint", a.externalTranslateEndpoint);
    f.field("external_translate_model", a.externalTranslateModel);
    f.field("external_translate_api_key", a.externalTranslateApiKey);
    f.enumField("external_asr_mode", a.externalAsrMode, { "builtin", "external" });
    f.field("external_asr_endpoint", a.externalAsrEndpoint);
    f.field("external_asr_model", a.externalAsrModel);
    f.field("external_asr_api_key", a.externalAsrApiKey);
    f.enumField("external_tts_mode", a.externalTtsMode, { "system", "builtin", "external" });
    f.field("external_tts_endpoint", a.externalTtsEndpoint);
    f.field("external_tts_model", a.externalTtsModel);
    f.field("external_tts_voice", a.externalTtsVoice);
    f.field("external_tts_api_key", a.externalTtsApiKey);
    f.field("external_tts_speed", a.externalTtsSpeed, 0.5, 2.0);
    f.field("cloud_endpoint", a.cloudEndpoint);
    f.field("cloud_model", a.cloudModel);
    f.field("cloud_api_key", a.cloudApiKey);
    f.field("cloud_vision_enabled", a.cloudVisionEnabled);
    f.field("cloud_fast_pipeline", a.cloudFastPipeline);
    f.field("cloud_translate_model", a.cloudTranslateModel);
    f.field("cloud_decision_model", a.cloudDecisionModel);
    f.field("gemini_api_key", a.geminiApiKey);
    f.field("gemini_translate_option", a.geminiTranslateOption);
    f.field("gemini_tts_voice", a.geminiTtsVoice);
    f.field("gemini_tts_speed", a.geminiTtsSpeed, 0.5, 2.0);
    f.enumField("gemini_tts_style", a.geminiTtsStyle, { "", "clear", "warm", "calm", "cheerful" });
    f.field("bailian_api_key", a.bailianApiKey);
    f.field("bailian_translate_option", a.bailianTranslateOption);
    f.field("bailian_tts_voice", a.bailianTtsVoice);
    f.field("bailian_tts_speed", a.bailianTtsSpeed, 0.5, 2.0);
    f.field("bailian_tts_pitch", a.bailianTtsPitch, 0.5, 2.0);
    f.field("openai_api_key", a.openaiApiKey);
    f.field("openai_tts_voice", a.openaiTtsVoice);
    f.field("openai_tts_speed", a.openaiTtsSpeed, 0.5, 2.0);
    f.enumField("openai_tts_style", a.openaiTtsStyle, { "", "clear", "warm", "calm", "cheerful" });
    f.field("custom_cloud_endpoint", a.customCloudEndpoint);
    f.field("custom_cloud_model", a.customCloudModel);
    f.field("custom_cloud_api_key", a.customCloudApiKey);
    f.field("custom_cloud_fast_pipeline", a.customCloudFastPipeline);
    f.field("custom_cloud_translate_model", a.customCloudTranslateModel);
    f.field("custom_cloud_decision_model", a.customCloudDecisionModel);
    f.field("custom_cloud_tts_model", a.customCloudTtsModel);
    f.field("custom_cloud_tts_voice", a.customCloudTtsVoice);
    f.field("custom_cloud_tts_speed", a.customCloudTtsSpeed, 0.5, 2.0);
    f.field("local_tts_voice_kokoro", a.localTtsVoiceKokoro);
    f.field("local_tts_speed_kokoro", a.localTtsSpeedKokoro, 0.5, 2.0);
    f.field("local_tts_voice_lfm", a.localTtsVoiceLfm);
    f.field("local_tts_speed_lfm", a.localTtsSpeedLfm, 0.5, 2.0);
    f.field("local_tts_voice_tiny_voca", a.localTtsVoiceTinyVoca);
    f.field("local_tts_speed_tiny_voca", a.localTtsSpeedTinyVoca, 0.5, 2.0);
    f.field("local_tts_voice_custom", a.localTtsVoiceCustom);
    f.field("local_tts_speed_custom", a.localTtsSpeedCustom, 0.5, 2.0);
    f.field("hf_mirror_url", a.hfMirrorUrl);
    f.field("hf_token", a.hfToken);
    f.field("timeout_ms", a.timeoutMs, 2000, 60000);
}

template <typename Ml, typename F>
void visitManagedLlamaFields(Ml& m, const F& f) {
    f.field("auto_start", m.autoStart);
    f.field("server_exe", m.serverExe);
    f.field("model_path", m.modelPath);
    f.field("mmproj_path", m.mmprojPath);
    f.field("model_alias", m.modelAlias);
    f.field("port", m.port);
    f.field("gpu_layers", m.gpuLayers);
    f.field("ctx_size", m.ctxSize);
    f.enumField("accel_mode", m.accelMode, { "auto", "gpu", "npu", "cpu" });
    f.field("accel_device", m.accelDevice);
    f.enumField("flash_attn", m.flashAttn, { "auto", "on", "off" });
    f.field("cpu_threads", m.cpuThreads, 0, 256);
    f.field("translate_auto_start", m.translateAutoStart);
    f.field("translate_model_path", m.translateModelPath);
    f.field("translate_model_alias", m.translateModelAlias);
    f.field("translate_port", m.translatePort);
    f.field("translate_gpu_layers", m.translateGpuLayers);
    f.field("translate_ctx_size", m.translateCtxSize);
}

void readVkArray(const JsonValue& root, const char* key, std::vector<int>& dst, bool allowEmpty) {
    if (!root.has(key) || !root.get(key).isArray()) return;
    std::vector<int> vks;
    for (const auto& item : root.get(key).asArray()) {
        int vk = item.isString() ? keyNameToVk(item.asString())
               : (item.isNumber() ? item.asInt() : 0);
        if (vk > 0 && vk < 256) vks.push_back(vk);
    }
    if (allowEmpty || !vks.empty()) dst = std::move(vks);
}

JsonValue makeVkArray(const std::vector<int>& vks) {
    JsonValue arr = JsonValue::array();
    for (int vk : vks) arr.push_back(vkToKeyName(vk));
    return arr;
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

    visitAppScalarFields(cfg, ConfigLoader{ root });
    if (cfg.trackpadLookupGesture == "three_finger_tap") {
        cfg.trackpadLookupGesture = "quicklook";
    }
    readVkArray(root, "shortcut", cfg.shortcutVks, false);
    readVkArray(root, "paragraph_drag_trigger", cfg.paragraphDragVks, true);
    readVkArray(root, "paragraph_shortcut", cfg.paragraphShortcutVks, true);
    readVkArray(root, "caption_shortcut", cfg.captionShortcutVks, true);

    // Legacy config.json without onboarding_completed -> don't interrupt existing users
    cfg.onboardingCompleted = root.get("onboarding_completed").asBool(true);
    cfg.onboardingStep = std::clamp(root.get("onboarding_step").asInt(0), 0, 3);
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
        const bool hasExtFields = ai.has("external_endpoint") || ai.has("external_model");
        visitAiScalarFields(dst, ConfigLoader{ ai });
        dst.externalVisionEnabled = ai.has("external_vision_enabled")
            ? ai.get("external_vision_enabled").asBool(dst.externalVisionEnabled)
            : dst.visionEnabled;

        if (ai.get("managed_llama").isObject()) {
            visitManagedLlamaFields(dst.managedLlama, ConfigLoader{ ai.get("managed_llama") });
            dst.managedLlama.accelDevice = trimAscii(dst.managedLlama.accelDevice);
        }

        if (ai.has("cloud_api_mode")) {
            readEnum(ai, "cloud_api_mode", dst.cloudApiMode, { "gemini", "bailian", "openai", "custom" });
            if (dst.isExplicitOfficialCloudMode()) {
                applyOfficialCloudApiMode(dst, inferCloudApiMode(dst));
            }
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
        syncCloudProfilesOnLoad(cfg);
    }

    return true;
}

bool saveConfig(const std::wstring& path, const AppConfig& cfg) {
    AppConfig norm = cfg;
    if (!norm.ai.cloudApiMode.empty() || norm.ai.effectiveProvider() == AiProvider::CloudApi ||
        !trimAscii(norm.ai.cloudApiKey).empty()) {
        stashCloudProfile(norm, inferCloudApiMode(norm.ai));
    }

    JsonValue root = JsonValue::object();
    visitAppScalarFields(norm, ConfigSaver{ root });
    root["shortcut"] = makeVkArray(norm.shortcutVks);
    root["paragraph_drag_trigger"] = makeVkArray(norm.paragraphDragVks);
    root["paragraph_shortcut"] = makeVkArray(norm.paragraphShortcutVks);
    root["caption_shortcut"] = makeVkArray(norm.captionShortcutVks);
    root["onboarding_completed"] = norm.onboardingCompleted;
    root["onboarding_step"] = norm.onboardingCompleted ? 0 : std::clamp(norm.onboardingStep, 0, 3);
    root["history_enabled"] = norm.historyEnabled;

    JsonValue srcLangs = JsonValue::array();
    for (const auto& sl : norm.sourceLanguages) if (!sl.empty()) srcLangs.push_back(sl);
    root["source_languages"] = std::move(srcLangs);

    JsonValue dicts = JsonValue::array();
    for (const auto& d : norm.dictionaries) dicts.push_back(d);
    root["dictionaries"] = std::move(dicts);

    JsonValue ai = JsonValue::object();
    visitAiScalarFields(norm.ai, ConfigSaver{ ai });
    ai["provider"] = aiProviderToString(norm.ai.effectiveProvider());
    if (!norm.ai.cloudApiMode.empty()) {
        ai["cloud_api_mode"] = cloudApiModeToString(inferCloudApiMode(norm.ai));
    }
    ai["external_vision_enabled"] = norm.ai.externalVisionEnabled;

    JsonValue ml = JsonValue::object();
    visitManagedLlamaFields(norm.ai.managedLlama, ConfigSaver{ ml });
    ai["managed_llama"] = std::move(ml);
    root["ai"] = std::move(ai);

    return writeJsonFileW(path, root, 2);
}

const OfficialCloudApiSpec& officialCloudApiSpec(CloudApiMode mode) {
    static constexpr OfficialCloudApiSpec kGemini{
        CloudApiMode::GeminiOfficial,
        "gemini",
        "https://generativelanguage.googleapis.com/v1beta",
        "gemini-3.5-flash-lite",
        true,
        "gemini-helium",
        "gemini-decision-2",
        "AIza..."
    };
    static constexpr OfficialCloudApiSpec kBailian{
        CloudApiMode::BailianOfficial,
        "bailian",
        "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions",
        "qwen4-35b-a3b",
        true,
        "qwen3.8-flash",
        "qwen4-35b-a3b",
        "sk-..."
    };
    static constexpr OfficialCloudApiSpec kOpenAi{
        CloudApiMode::OpenAiOfficial,
        "openai",
        "https://api.openai.com/v1/chat/completions",
        "gpt-4o-mini",
        false,
        "",
        "",
        "sk-..."
    };
    if (mode == CloudApiMode::GeminiOfficial) return kGemini;
    if (mode == CloudApiMode::BailianOfficial) return kBailian;
    return kOpenAi;
}

const std::vector<GeminiTranslateOption>& officialGeminiTranslateOptions() {
    static const std::vector<GeminiTranslateOption> kOpts = {
        { "gemini-helium",           "Gemini Helium",           "gemini-helium",         false },
        { "gemini-3.5-flash-lite",   "Gemini 3.5 Flash-Lite",   "gemini-3.5-flash-lite", false },
        { "gemini-4-live-translate", "Gemini 4 Live Translate", "gemini-helium",         true  }
    };
    return kOpts;
}

const std::vector<GeminiTranslateOption>& officialBailianTranslateOptions() {
    static const std::vector<GeminiTranslateOption> kOpts = {
        { "qwen3.8-flash",                         "Qwen 3.8 Flash",          "qwen3.8-flash", false },
        { "qwen4-35b-a3b",                         "Qwen4 35B-A3B",           "qwen4-35b-a3b", false },
        { "qwen3.8-livetranslate-flash-realtime",  "Qwen 3.8 Live Translate", "qwen3.8-flash", true  }
    };
    return kOpts;
}

const std::vector<GeminiTranslateOption>& officialCloudTranslateOptions(CloudApiMode mode) {
    return (mode == CloudApiMode::BailianOfficial) ? officialBailianTranslateOptions()
                                                   : officialGeminiTranslateOptions();
}

bool isOfficialGeminiTranslateModel(const std::string& model) {
    const std::string lo = toLowerAscii(trimAscii(model));
    return lo == "gemini-helium" || lo == "gemini-3.5-flash-lite";
}

bool isOfficialBailianTranslateModel(const std::string& model) {
    const std::string lo = toLowerAscii(trimAscii(model));
    return lo == "qwen4-35b-a3b" || lo == "qwen3.8-flash";
}

int findOfficialCloudTranslateOptionIdx(const AppConfig& cfg, CloudApiMode mode) {
    if (cfg.captionUseLiveTranslate) return 2;
    const std::string lo = toLowerAscii(trimAscii(cfg.ai.cloudTranslateModel));
    if (mode == CloudApiMode::BailianOfficial) {
        return (lo == "qwen4-35b-a3b") ? 1 : 0;
    }
    return (lo == "gemini-3.5-flash-lite") ? 1 : 0;
}

int findOfficialGeminiTranslateOptionIdx(const AppConfig& cfg) {
    return findOfficialCloudTranslateOptionIdx(cfg, CloudApiMode::GeminiOfficial);
}

void applyOfficialCloudTranslateOption(AppConfig& cfg, CloudApiMode mode, int idx) {
    const auto& opts = officialCloudTranslateOptions(mode);
    if (idx < 0 || idx >= static_cast<int>(opts.size())) idx = 0;
    const auto& opt = opts[static_cast<size_t>(idx)];
    cfg.ai.cloudTranslateModel = opt.textModel;
    cfg.captionUseLiveTranslate = opt.useLiveTranslate;
    if (mode == CloudApiMode::GeminiOfficial) {
        cfg.ai.geminiTranslateOption = opt.id;
    } else if (mode == CloudApiMode::BailianOfficial) {
        cfg.ai.bailianTranslateOption = opt.id;
    }
}

void applyOfficialGeminiTranslateOption(AppConfig& cfg, int idx) {
    applyOfficialCloudTranslateOption(cfg, CloudApiMode::GeminiOfficial, idx);
}

namespace {

int findTranslateOptionIdxById(CloudApiMode mode, const std::string& optId) {
    const std::string lo = toLowerAscii(trimAscii(optId));
    if (lo.empty()) return -1;
    const auto& opts = officialCloudTranslateOptions(mode);
    for (size_t i = 0; i < opts.size(); ++i) {
        if (toLowerAscii(opts[i].id) == lo) return static_cast<int>(i);
    }
    return -1;
}

} // namespace

std::string cloudApiKeyForMode(const AiConfig& ai, CloudApiMode mode) {
    const std::string* slot = &ai.customCloudApiKey;
    if (mode == CloudApiMode::GeminiOfficial) slot = &ai.geminiApiKey;
    else if (mode == CloudApiMode::BailianOfficial) slot = &ai.bailianApiKey;
    else if (mode == CloudApiMode::OpenAiOfficial) slot = &ai.openaiApiKey;
    if (!slot->empty()) return *slot;
    return (inferCloudApiMode(ai) == mode) ? ai.cloudApiKey : std::string{};
}

void setCloudApiKeyForMode(AiConfig& ai, CloudApiMode mode, const std::string& key) {
    if (mode == CloudApiMode::GeminiOfficial) ai.geminiApiKey = key;
    else if (mode == CloudApiMode::BailianOfficial) ai.bailianApiKey = key;
    else if (mode == CloudApiMode::OpenAiOfficial) ai.openaiApiKey = key;
    else ai.customCloudApiKey = key;
    if (inferCloudApiMode(ai) == mode) ai.cloudApiKey = key;
}

void stashCloudProfile(AppConfig& cfg, CloudApiMode mode) {
    auto& a = cfg.ai;
    const std::string activeVoice = trimAscii(cfg.ttsCloudVoice);
    switch (mode) {
        case CloudApiMode::GeminiOfficial: {
            a.geminiApiKey = a.cloudApiKey;
            const auto& opts = officialGeminiTranslateOptions();
            a.geminiTranslateOption = opts[static_cast<size_t>(findOfficialCloudTranslateOptionIdx(cfg, mode))].id;
            if (!activeVoice.empty() && !isKnownOpenAiTtsVoice(activeVoice) && !isKnownBailianTtsVoice(activeVoice)) {
                a.geminiTtsVoice = activeVoice;
            }
            break;
        }
        case CloudApiMode::BailianOfficial: {
            a.bailianApiKey = a.cloudApiKey;
            const auto& opts = officialBailianTranslateOptions();
            a.bailianTranslateOption = opts[static_cast<size_t>(findOfficialCloudTranslateOptionIdx(cfg, mode))].id;
            if (!isKnownGeminiTtsVoice(activeVoice) && !isKnownOpenAiTtsVoice(activeVoice) &&
                !isLegacyQwen3TtsVoiceName(activeVoice)) {
                a.bailianTtsVoice = activeVoice;
            }
            break;
        }
        case CloudApiMode::OpenAiOfficial:
            a.openaiApiKey = a.cloudApiKey;
            if (!activeVoice.empty() && !isKnownGeminiTtsVoice(activeVoice) && !isKnownBailianTtsVoice(activeVoice)) {
                a.openaiTtsVoice = activeVoice;
            }
            break;
        case CloudApiMode::Custom:
            a.customCloudEndpoint = a.cloudEndpoint;
            a.customCloudModel = a.cloudModel;
            a.customCloudApiKey = a.cloudApiKey;
            a.customCloudFastPipeline = a.cloudFastPipeline;
            a.customCloudTranslateModel = a.cloudTranslateModel;
            a.customCloudDecisionModel = a.cloudDecisionModel;
            a.customCloudTtsModel = trimAscii(cfg.ttsCloudModel);
            a.customCloudTtsVoice = activeVoice;
            break;
    }
}

void activateCloudProfile(AppConfig& cfg, CloudApiMode mode) {
    auto& a = cfg.ai;
    switch (mode) {
        case CloudApiMode::GeminiOfficial: {
            applyOfficialCloudApiMode(a, mode);
            a.cloudApiKey = a.geminiApiKey;
            const int idx = findTranslateOptionIdxById(mode, a.geminiTranslateOption);
            applyOfficialCloudTranslateOption(cfg, mode, idx >= 0 ? idx : 0);
            std::string gv = trimAscii(a.geminiTtsVoice);
            if (gv.empty() || isKnownOpenAiTtsVoice(gv) || isKnownBailianTtsVoice(gv)) gv = "Kore";
            a.geminiTtsVoice = gv;
            cfg.ttsCloudVoice = gv;
            break;
        }
        case CloudApiMode::BailianOfficial: {
            applyOfficialCloudApiMode(a, mode);
            a.cloudApiKey = a.bailianApiKey;
            const int idx = findTranslateOptionIdxById(mode, a.bailianTranslateOption);
            applyOfficialCloudTranslateOption(cfg, mode, idx >= 0 ? idx : 0);
            std::string bv = trimAscii(a.bailianTtsVoice);
            if (isKnownGeminiTtsVoice(bv) || isKnownOpenAiTtsVoice(bv) || isLegacyQwen3TtsVoiceName(bv)) {
                bv.clear();
            }
            a.bailianTtsVoice = bv;
            cfg.ttsCloudVoice = bv;
            break;
        }
        case CloudApiMode::OpenAiOfficial: {
            applyOfficialCloudApiMode(a, mode);
            a.cloudApiKey = a.openaiApiKey;
            cfg.captionUseLiveTranslate = false;
            std::string ov = trimAscii(a.openaiTtsVoice);
            if (ov.empty() || isKnownGeminiTtsVoice(ov) || isKnownBailianTtsVoice(ov)) ov = "coral";
            a.openaiTtsVoice = ov;
            cfg.ttsCloudVoice = ov;
            break;
        }
        case CloudApiMode::Custom:
            a.cloudApiMode = "custom";
            a.cloudEndpoint = a.customCloudEndpoint.empty()
                ? "https://api.openai.com/v1/chat/completions"
                : a.customCloudEndpoint;
            a.cloudModel = a.customCloudModel;
            a.cloudApiKey = a.customCloudApiKey;
            a.cloudFastPipeline = a.customCloudFastPipeline;
            a.cloudTranslateModel = a.customCloudTranslateModel;
            a.cloudDecisionModel = a.customCloudDecisionModel;
            cfg.ttsCloudModel = a.customCloudTtsModel;
            cfg.ttsCloudVoice = a.customCloudTtsVoice;
            cfg.captionUseLiveTranslate = false;
            break;
    }
}

void switchCloudProfile(AppConfig& cfg, CloudApiMode prevMode, CloudApiMode nextMode) {
    if (prevMode != nextMode) {
        stashCloudProfile(cfg, prevMode);
    }
    activateCloudProfile(cfg, nextMode);
}

void syncCloudProfilesOnLoad(AppConfig& cfg) {
    auto& a = cfg.ai;
    const CloudApiMode cm = inferCloudApiMode(a);
    const std::string legacyKey = trimAscii(a.cloudApiKey);
    const std::string legacyVoice = trimAscii(cfg.ttsCloudVoice);
    const bool hasAnyPerProv =
        !a.geminiApiKey.empty() || !a.geminiTranslateOption.empty() ||
        !a.bailianApiKey.empty() || !a.bailianTranslateOption.empty() ||
        !a.openaiApiKey.empty() || !a.customCloudEndpoint.empty() ||
        !a.customCloudModel.empty() || !a.customCloudApiKey.empty();

    if (!legacyKey.empty()) {
        if (cm == CloudApiMode::GeminiOfficial && a.geminiApiKey.empty()) {
            if (legacyKey.rfind("sk-ws-", 0) == 0 || legacyKey.rfind("sk-sp-", 0) == 0) {
                if (a.bailianApiKey.empty()) a.bailianApiKey = legacyKey;
                a.cloudApiKey.clear();
            } else {
                a.geminiApiKey = legacyKey;
            }
        } else if (cm == CloudApiMode::BailianOfficial && a.bailianApiKey.empty()) {
            if (legacyKey.rfind("AIza", 0) == 0) {
                if (a.geminiApiKey.empty()) a.geminiApiKey = legacyKey;
                a.cloudApiKey.clear();
            } else {
                a.bailianApiKey = legacyKey;
            }
        } else if (cm == CloudApiMode::OpenAiOfficial && a.openaiApiKey.empty()) {
            a.openaiApiKey = legacyKey;
        } else if (cm == CloudApiMode::Custom && a.customCloudApiKey.empty()) {
            a.customCloudApiKey = legacyKey;
        }
    }

    // Migrate legacy shared tts_cloud_voice / tts_cloud_model into the active provider's
    // isolated voice slot only when compatible with that provider.
    if (!legacyVoice.empty()) {
        if (cm == CloudApiMode::GeminiOfficial &&
            (a.geminiTtsVoice.empty() || a.geminiTtsVoice == "Kore") &&
            !isKnownOpenAiTtsVoice(legacyVoice) && !isKnownBailianTtsVoice(legacyVoice)) {
            a.geminiTtsVoice = legacyVoice;
        } else if (cm == CloudApiMode::BailianOfficial &&
                   a.bailianTtsVoice.empty() &&
                   !isKnownGeminiTtsVoice(legacyVoice) && !isKnownOpenAiTtsVoice(legacyVoice) &&
                   !isLegacyQwen3TtsVoiceName(legacyVoice)) {
            a.bailianTtsVoice = legacyVoice;
        } else if (cm == CloudApiMode::OpenAiOfficial &&
                   (a.openaiTtsVoice.empty() || a.openaiTtsVoice == "coral") &&
                   !isKnownGeminiTtsVoice(legacyVoice) && !isKnownBailianTtsVoice(legacyVoice)) {
            a.openaiTtsVoice = legacyVoice;
        } else if (cm == CloudApiMode::Custom && a.customCloudTtsVoice.empty()) {
            a.customCloudTtsVoice = legacyVoice;
        }
    }
    if (cm == CloudApiMode::Custom && a.customCloudTtsModel.empty() && !trimAscii(cfg.ttsCloudModel).empty()) {
        a.customCloudTtsModel = trimAscii(cfg.ttsCloudModel);
    }

    const bool cloudConfigured = !a.cloudApiMode.empty() || a.effectiveProvider() == AiProvider::CloudApi;
    if (cm == CloudApiMode::GeminiOfficial && a.geminiTranslateOption.empty() && cloudConfigured) {
        const auto& opts = officialGeminiTranslateOptions();
        a.geminiTranslateOption = opts[static_cast<size_t>(findOfficialCloudTranslateOptionIdx(cfg, cm))].id;
    } else if (cm == CloudApiMode::BailianOfficial && a.bailianTranslateOption.empty() && cloudConfigured) {
        const auto& opts = officialBailianTranslateOptions();
        a.bailianTranslateOption = opts[static_cast<size_t>(findOfficialCloudTranslateOptionIdx(cfg, cm))].id;
    } else if (cm == CloudApiMode::Custom && a.customCloudEndpoint.empty() && a.customCloudModel.empty()) {
        stashCloudProfile(cfg, CloudApiMode::Custom);
    }

    if (hasAnyPerProv || cloudConfigured || !legacyKey.empty()) {
        const std::string savedExplicitMode = a.cloudApiMode;
        activateCloudProfile(cfg, cm);
        if (savedExplicitMode.empty()) a.cloudApiMode.clear();
    }
}

CloudApiMode inferCloudApiMode(const AiConfig& ai) {
    const std::string explicitMode = toLowerAscii(trimAscii(ai.cloudApiMode));
    if (explicitMode == "gemini") return CloudApiMode::GeminiOfficial;
    if (explicitMode == "bailian") return CloudApiMode::BailianOfficial;
    if (explicitMode == "openai") return CloudApiMode::OpenAiOfficial;
    if (explicitMode == "custom") return CloudApiMode::Custom;

    std::string ep = toLowerAscii(trimAscii(ai.cloudEndpoint));
    while (ep.size() > 1 && ep.back() == '/') ep.pop_back();
    const std::string md = toLowerAscii(trimAscii(ai.cloudModel));
    const std::string tr = toLowerAscii(trimAscii(ai.cloudTranslateModel));
    const std::string dc = toLowerAscii(trimAscii(ai.cloudDecisionModel));

    const auto& gem = officialCloudApiSpec(CloudApiMode::GeminiOfficial);
    const bool isLegacyOfficialGemTrans = (tr == "gemini-3.6-flash" || tr == "gemini-3.8-flash");
    if ((ep == "https://generativelanguage.googleapis.com/v1beta" ||
         ep == "https://generativelanguage.googleapis.com") &&
        (md.empty() || md == gem.primaryModel) &&
        (tr.empty() || tr == gem.translateModel || isOfficialGeminiTranslateModel(tr) || isLegacyOfficialGemTrans) &&
        (dc.empty() || dc == gem.decisionModel)) {
        return CloudApiMode::GeminiOfficial;
    }

    const auto& bln = officialCloudApiSpec(CloudApiMode::BailianOfficial);
    const bool isBailianOfficialEp =
        (ep == "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions" ||
         ep == "https://dashscope.aliyuncs.com/compatible-mode/v1" ||
         ep == "https://dashscope.aliyuncs.com" ||
         ep == "https://dashscope-intl.aliyuncs.com/compatible-mode/v1/chat/completions" ||
         ep == "https://dashscope-intl.aliyuncs.com/compatible-mode/v1" ||
         ep == "https://dashscope-intl.aliyuncs.com" ||
         ep == "https://dashscope-us.aliyuncs.com/compatible-mode/v1/chat/completions" ||
         ep == "https://dashscope-us.aliyuncs.com/compatible-mode/v1" ||
         ep == "https://dashscope-us.aliyuncs.com");
    if (isBailianOfficialEp &&
        (md.empty() || md == bln.primaryModel) &&
        (tr.empty() || tr == bln.translateModel || isOfficialBailianTranslateModel(tr)) &&
        (dc.empty() || dc == bln.decisionModel)) {
        return CloudApiMode::BailianOfficial;
    }

    const auto& oai = officialCloudApiSpec(CloudApiMode::OpenAiOfficial);
    if ((ep == "https://api.openai.com/v1/chat/completions" ||
         ep == "https://api.openai.com/v1" ||
         ep == "https://api.openai.com") &&
        (md.empty() || md == oai.primaryModel) &&
        !ai.cloudFastPipeline && tr.empty() && dc.empty()) {
        return CloudApiMode::OpenAiOfficial;
    }

    return CloudApiMode::Custom;
}

void applyOfficialCloudApiMode(AiConfig& ai, CloudApiMode mode) {
    if (mode == CloudApiMode::Custom) {
        ai.cloudApiMode = "custom";
        return;
    }
    const auto& s = officialCloudApiSpec(mode);
    ai.cloudApiMode = s.modeKey;
    ai.cloudEndpoint = s.endpoint;
    ai.cloudModel = s.primaryModel;
    ai.cloudFastPipeline = s.fastPipeline;
    if (mode == CloudApiMode::GeminiOfficial && isOfficialGeminiTranslateModel(ai.cloudTranslateModel)) {
        ai.cloudTranslateModel = toLowerAscii(trimAscii(ai.cloudTranslateModel));
    } else if (mode == CloudApiMode::BailianOfficial && isOfficialBailianTranslateModel(ai.cloudTranslateModel)) {
        ai.cloudTranslateModel = toLowerAscii(trimAscii(ai.cloudTranslateModel));
    } else {
        ai.cloudTranslateModel = s.translateModel;
    }
    ai.cloudDecisionModel = s.decisionModel;
}

void applyFreshInstallTouchpadDefaults(AppConfig& cfg, const platform::TouchpadCapabilities& tp) {
    if (tp.hasTouchpad) {
        cfg.trackpadLookupGesture = "quicklook";
        cfg.paragraphDragVks = { KeyCode::Alt, KeyCode::LButton };
    } else {
        cfg.trackpadLookupGesture = "off";
    }
}

} // namespace hoverdict
