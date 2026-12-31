#pragma once

#include "audio/tts_local.h"
#include "common/types.h"

#include <atomic>
#include <string>
#include <vector>

namespace hoverdict {

enum class TtsVoicePlatform {
    SystemOs = 0,        // Host OS built-in synthesizer (Windows WinRT or macOS AVSpeechSynthesizer)
    GeminiOfficial = 1,  // Official Google Gemini TTS (gemini-3.8-flash-lite-tts)
    BailianOfficial = 2, // Official Alibaba Cloud Bailian TTS (qwen-audio-3.1-tts-flash)
    OpenAiOfficial = 3,  // Official OpenAI TTS (gpt-4o-mini-tts)
    CloudCustom = 4,     // Custom / third-party Cloud TTS endpoint
    LocalKokoro = 5,     // Built-in Local Kokoro-82M GGUF
    LocalLfmAudio = 6,   // Built-in Local LFM3-Audio 2B GGUF
    LocalTinyVoca = 7,   // Built-in Local Tiny-Voca 4.5M GGUF
    LocalGeneric = 8,    // Other custom local GGUF TTS model
    ExternalApi = 9      // External Local TTS HTTP API (/v1/audio/speech or /tts)
};

enum class TtsVoiceGender {
    Unspecified = 0,
    Female = 1,
    Male = 2,
    Neutral = 3
};

struct TtsVoiceOption {
    std::string id;            // Wire voice ID (empty = smart Auto/default for that platform)
    std::string displayName;   // Human-readable name (e.g. "Kore", "Heart (af_heart)", "Emily (UK)")
    TtsVoiceGender gender = TtsVoiceGender::Unspecified;
    std::string styleTag;      // Concise trait (e.g. "Firm", "Warm & friendly", "Premium", "Multilingual")
    std::string languageTag;   // Empty = multilingual; or BCP-47/short tag ("en-US", "en-GB", "ja-JP") for language-bound voices
    bool isDefault = false;
    bool isAuto = false;
    bool isCustomDiscovered = false; // True when merged from live API discovery (e.g. Gemini GET /v1beta/voices)
};

struct TtsDemoSample {
    std::string langCode;    // Canonical demo code: "en-US", "en-GB", "zh-CN", "zh-TW", "ja", "ko", "es", "fr", "de", "ru", "tr", "ar", "pt", "it"
    std::string shortLabel;  // Compact chip label: "EN-US", "EN-GB", "中文", "繁體", "日本語", "한국어", "ES", "FR", ...
    std::string nativeLabel; // Full label: "English (US)", "简体中文", "日本語", ...
    std::string sampleText;  // Natural 1-sentence demo utterance in that language
    bool isTargetLang = false;
    bool isSourceLang = false;
};

struct SystemTtsVoiceInfo {
    std::string id;          // Exact OS voice identifier (WinRT VoiceInformation::Id or AVSpeechSynthesisVoice.identifier)
    std::string displayName; // Friendly display name (e.g. "Microsoft Aria Online", "Samantha")
    std::string language;    // BCP-47 language tag (e.g. "en-US", "ja-JP", "zh-CN")
    std::string gender;      // "Female", "Male", or ""
    std::string quality;     // e.g. "Premium", "Enhanced", or ""
};

// Official curated voice catalogs per platform/model
const std::vector<TtsVoiceOption>& officialGeminiTtsVoices();
const std::vector<TtsVoiceOption>& officialOpenAiTtsVoices();
const std::vector<TtsVoiceOption>& officialBailianTtsVoices(const std::string& model = {});
const std::vector<TtsVoiceOption>& localTtsVoicesForFamily(LocalTtsFamily family);
std::vector<TtsVoiceOption> presetVoicesForEndpointAndModel(const std::string& endpoint,
                                                            const std::string& model);
std::vector<TtsVoiceOption> buildSystemTtsVoiceOptions(const std::vector<SystemTtsVoiceInfo>& osVoices);

// Known voice validators (single source of truth shared by tts_cloud.cpp & config migration)
bool isLegacyQwen3TtsModelName(const std::string& model);
bool isLegacyQwen3TtsVoiceName(const std::string& voice);
bool isBailianEnglishOnlyVoice(const std::string& voice);
bool isKnownBailianTtsVoice(const std::string& voice);
bool isKnownGeminiTtsVoice(const std::string& voice);
bool isKnownOpenAiTtsVoice(const std::string& voice);

// Dynamic Gemini Voices API (`GET /v1beta/voices`) URL builder, pure JSON parser, and live fetcher.
// Merges any newly added official or user-created custom voices onto the curated 30-voice catalog.
std::string buildGeminiListVoicesUrl(const std::string& endpoint);
std::vector<TtsVoiceOption> parseGeminiVoicesListJson(const std::string& jsonBody);
std::vector<TtsVoiceOption> mergeGeminiVoiceCatalog(const std::vector<TtsVoiceOption>& discovered);
std::vector<TtsVoiceOption> fetchGeminiVoicesFromApi(const std::string& endpoint,
                                                     const std::string& apiKey,
                                                     const std::atomic<bool>* cancelFlag = nullptr,
                                                     int timeoutMs = 6000);

struct TtsPlatformExtraCaps {
    bool supportsSpeed = false; // Speaking speed multiplier (0.75x..1.5x)
    bool supportsPitch = false; // Voice pitch (Low / Normal / High)
    bool supportsStyle = false; // Delivery style preset (Default / Clear / Warm / Calm / Cheerful)
};

// Platform resolution & decoupled per-platform voice / extra API settings get/set
TtsVoicePlatform localFamilyToVoicePlatform(LocalTtsFamily family);
TtsVoicePlatform resolveActiveTtsVoicePlatform(const AppConfig& cfg,
                                               const std::vector<InstalledModel>& installed = {});
TtsPlatformExtraCaps ttsPlatformExtraCaps(TtsVoicePlatform platform);
std::string getConfiguredTtsVoice(const AppConfig& cfg, TtsVoicePlatform platform);
void setConfiguredTtsVoice(AppConfig& cfg, TtsVoicePlatform platform, const std::string& voiceId);
double getConfiguredTtsSpeed(const AppConfig& cfg, TtsVoicePlatform platform);
void setConfiguredTtsSpeed(AppConfig& cfg, TtsVoicePlatform platform, double speed);
double getConfiguredTtsPitch(const AppConfig& cfg, TtsVoicePlatform platform);
void setConfiguredTtsPitch(AppConfig& cfg, TtsVoicePlatform platform, double pitch);
std::string getConfiguredTtsStyle(const AppConfig& cfg, TtsVoicePlatform platform);
void setConfiguredTtsStyle(AppConfig& cfg, TtsVoicePlatform platform, const std::string& styleKey);
std::string normalizeTtsStyleKey(const std::string& raw);
std::string ttsSpeedDirectiveEnglish(double speed);
std::string ttsStyleDirectiveEnglish(const std::string& styleKey);
const std::vector<double>& ttsSpeedPresets();
const std::vector<double>& ttsPitchPresets();
const std::vector<std::string>& ttsStylePresets();
int findTtsSpeedPresetIdx(double speed);
int findTtsPitchPresetIdx(double pitch);
int findTtsStylePresetIdx(const std::string& styleKey);
std::string formatTtsSpeedLabel(double speed);
std::string defaultTtsVoiceForPlatform(TtsVoicePlatform platform, const std::string& accent = "us");
bool ttsVoicePlatformAllowsCustomText(TtsVoicePlatform platform);

// Voice display helpers (English/neutral traits cleanly formatted for picker & dropdown rows)
std::string formatTtsVoiceGender(TtsVoiceGender g);
std::string formatTtsVoiceSubtitle(const TtsVoiceOption& opt);
const TtsVoiceOption* findTtsVoiceOption(const std::vector<TtsVoiceOption>& list,
                                         const std::string& voiceId);

// Target-language-prioritized demo sentences & language filtering per platform/voice
const std::vector<TtsDemoSample>& allTtsDemoSamples();
std::string targetLanguageToDemoLangCode(const std::string& targetLanguage, const std::string& accent = "us");
std::string sourceLanguageToDemoLangCode(const std::string& sourceLang, const std::string& accent = "us");
bool isDemoLangSupportedByPlatformVoice(TtsVoicePlatform platform,
                                        const std::string& voiceId,
                                        const std::string& voiceLangTag,
                                        const std::string& demoLangCode);
std::vector<TtsDemoSample> demoSamplesForContext(const AppConfig& cfg,
                                                 TtsVoicePlatform platform,
                                                 const std::string& voiceId,
                                                 const std::string& voiceLangTag = {});
const TtsDemoSample& findDemoSampleByLangCode(const std::string& demoLangCode,
                                              const std::string& accent = "us");

} // namespace hoverdict
