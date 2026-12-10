#include "audio/tts_engine.h"
#include "common/log.h"
#include "common/utf8.h"

#include <windows.h>
#include <mmsystem.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.SpeechSynthesis.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

using namespace winrt;
using namespace winrt::Windows::Media::SpeechSynthesis;
using namespace winrt::Windows::Storage::Streams;

namespace hoverdict {

namespace {

uint32_t readU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// Computes exact WAV playback duration in ms from RIFF chunks so PlaySoundW(SND_ASYNC)
// can wait interruptibly on a condition_variable without blocking the UI thread.
int computeWavDurationMs(const std::vector<uint8_t>& wav) {
    if (wav.size() < 44 || std::memcmp(wav.data(), "RIFF", 4) != 0 ||
        std::memcmp(wav.data() + 8, "WAVE", 4) != 0) {
        return 2500;
    }
    uint32_t byteRate = 0;
    uint32_t dataSize = 0;
    size_t pos = 12;
    while (pos + 8 <= wav.size()) {
        uint32_t chunkSize = readU32LE(wav.data() + pos + 4);
        if (pos + 8 + chunkSize > wav.size()) break;
        if (std::memcmp(wav.data() + pos, "fmt ", 4) == 0 && chunkSize >= 12) {
            byteRate = readU32LE(wav.data() + pos + 8 + 8);
        } else if (std::memcmp(wav.data() + pos, "data", 4) == 0) {
            dataSize = chunkSize;
        }
        pos += 8 + chunkSize + (chunkSize & 1u);
    }
    if (byteRate == 0 || dataSize == 0) return 2500;
    uint64_t ms = (static_cast<uint64_t>(dataSize) * 1000ULL) / byteRate;
    return static_cast<int>(std::max<uint64_t>(120ULL, std::min<uint64_t>(60000ULL, ms + 90ULL)));
}

} // namespace

TtsEngine::TtsEngine() = default;
TtsEngine::~TtsEngine() { stop(); }

void TtsEngine::start(StateCallback onStateChanged) {
    stop();
    std::lock_guard<std::mutex> lock(mu_);
    onState_ = std::move(onStateChanged);
    running_ = true;
    // Lazy initialization: defer worker thread + WinRT SpeechSynthesizer creation until the
    // first speakAsync() call so standby consumes 0 threads and 0 audio subsystem resources.
}

void TtsEngine::stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_ && !worker_.joinable()) return;
        running_ = false;
        pendingText_.clear();
        ++pendingGen_;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void TtsEngine::updateConfig(const std::string& accent, const std::string& voiceHint) {
    std::lock_guard<std::mutex> lock(mu_);
    accent_ = accent;
    voiceHint_ = voiceHint;
}

uint64_t TtsEngine::speakAsync(const std::string& text) {
    if (text.empty()) return 0;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return 0;
        pendingText_ = text;
        gen = ++pendingGen_;
        if (!worker_.joinable()) {
            worker_ = std::thread([this]() { workerLoop(); });
        }
    }
    // Never call PlaySoundW on the UI thread; worker wakes immediately and cancels any active sound
    cv_.notify_one();
    return gen;
}

void TtsEngine::cancelPlayback() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_ || !worker_.joinable()) return;
        pendingText_.clear();
        ++pendingGen_;
    }
    cv_.notify_one();
}

void TtsEngine::workerLoop() {
    init_apartment(apartment_type::multi_threaded);

    SpeechSynthesizer synth{ nullptr };
    try {
        synth = SpeechSynthesizer();
    } catch (...) {
        logWarn("WinRT SpeechSynthesizer unavailable");
        {
            std::lock_guard<std::mutex> lock(mu_);
            running_ = false;
        }
        uninit_apartment();
        return;
    }

    auto detectTtsLangPrefix = [](const std::string& text) -> std::wstring {
        const ScriptCounts sc = countScriptsUtf8(text);
        if (sc.kana > 0) return L"ja";
        if (sc.hangul > 0) return L"ko";
        if (sc.cjk > 0 && sc.cjk * 2 >= sc.latin) return L"zh";
        if (sc.arabic > 0 && sc.arabic >= sc.latin) return L"ar";
        if (sc.cyrillic > 0 && sc.cyrillic >= sc.latin) return L"ru";
        if (sc.greek > 0 && sc.greek >= sc.latin) return L"el";
        return hasTurkishSpecificChars(text) ? L"tr" : L"en";
    };

    auto voices = SpeechSynthesizer::AllVoices();

    auto selectVoice = [&](const std::string& accent, const std::string& hint, const std::wstring& langPrefix) {
        try {
            const bool isEn = (langPrefix == L"en");
            std::wstring targetLang = isEn
                ? ((toLowerAscii(accent) == "uk") ? L"en-GB" : L"en-US")
                : langPrefix;
            std::wstring hintW = isEn ? utf8ToWide(toLowerAscii(hint)) : L"";
            VoiceInformation best{ nullptr };
            VoiceInformation exactMatch{ nullptr };
            VoiceInformation prefixMatch{ nullptr };
            VoiceInformation anyEn{ nullptr };

            for (const auto& v : voices) {
                std::wstring lang = v.Language().c_str();
                std::wstring name = v.DisplayName().c_str();
                if (!hintW.empty()) {
                    std::wstring lowName = utf8ToWide(toLowerAscii(wideToUtf8(name)));
                    if (lowName.find(hintW) != std::wstring::npos) {
                        best = v;
                        break;
                    }
                }
                auto hasAny = [&](std::initializer_list<const wchar_t*> names) {
                    for (const wchar_t* n : names) if (name.find(n) != std::wstring::npos) return true;
                    return false;
                };
                if (_wcsicmp(lang.c_str(), targetLang.c_str()) == 0) {
                    if (!exactMatch || hasAny({ L"Aria", L"Jenny", L"Zira", L"Yaoyao", L"Xiaoxiao" })) {
                        exactMatch = v;
                    }
                } else if (lang.size() >= langPrefix.size() &&
                           _wcsnicmp(lang.c_str(), langPrefix.c_str(), langPrefix.size()) == 0) {
                    if (!prefixMatch || hasAny({ L"Yaoyao", L"Huihui" })) prefixMatch = v;
                }
                if (lang.size() >= 2 && _wcsnicmp(lang.c_str(), L"en", 2) == 0 && !anyEn) {
                    anyEn = v;
                }
            }
            if (best) synth.Voice(best);
            else if (exactMatch) synth.Voice(exactMatch);
            else if (prefixMatch) synth.Voice(prefixMatch);
            else if (anyEn) synth.Voice(anyEn);
        } catch (...) {}
    };

    uint64_t lastGen = 0;
    std::string lastAccent, lastHint;
    std::wstring lastLangPrefix;

    while (true) {
        std::string text;
        std::string accent, hint;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [&]() { return !running_ || pendingGen_ != lastGen; });
            if (!running_) break;
            lastGen = pendingGen_;
            text = std::move(pendingText_);
            pendingText_.clear();
            accent = accent_;
            hint = voiceHint_;
        }

        if (text.empty()) {
            PlaySoundW(nullptr, nullptr, 0);
            continue;
        }

        std::wstring langPrefix = detectTtsLangPrefix(text);
        if (accent != lastAccent || hint != lastHint || langPrefix != lastLangPrefix) {
            selectVoice(accent, hint, langPrefix);
            lastAccent = accent;
            lastHint = hint;
            lastLangPrefix = langPrefix;
        }

        auto isSuperseded = [&]() {
            std::lock_guard<std::mutex> lock(mu_);
            return !running_ || pendingGen_ != lastGen;
        };

        try {
            std::wstring wtext = utf8ToWide(text);
            SpeechSynthesisStream stream = synth.SynthesizeTextToStreamAsync(wtext).get();
            if (isSuperseded()) {
                stream.Close();
                if (onState_) onState_(lastGen, false);
                continue;
            }
            uint64_t sz = stream.Size();
            if (sz > 44 && sz < 16 * 1024 * 1024) {
                DataReader reader(stream.GetInputStreamAt(0));
                reader.LoadAsync(static_cast<uint32_t>(sz)).get();
                std::vector<uint8_t> wav(static_cast<size_t>(sz));
                reader.ReadBytes(wav);
                reader.Close();
                stream.Close();

                if (isSuperseded()) {
                    if (onState_) onState_(lastGen, false);
                    continue;
                }

                int durationMs = computeWavDurationMs(wav);
                if (onState_) onState_(lastGen, true);
                // SND_ASYNC plays from `wav` while we wait interruptibly on cv_ (keeping `wav` alive until stopped!)
                if (PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr,
                               SND_MEMORY | SND_ASYNC | SND_NODEFAULT)) {
                    {
                        std::unique_lock<std::mutex> lock(mu_);
                        cv_.wait_for(lock, std::chrono::milliseconds(durationMs),
                                     [&]() { return !running_ || pendingGen_ != lastGen; });
                    }
                    // Stop playback cleanly BEFORE `wav` buffer is freed on scope exit!
                    PlaySoundW(nullptr, nullptr, 0);
                }
                if (onState_) onState_(lastGen, false);
            } else {
                stream.Close();
                if (onState_) onState_(lastGen, false);
            }
        } catch (const hresult_error& e) {
            logWarn("TTS synthesis error: " + wideToUtf8(std::wstring(e.message().c_str())));
            PlaySoundW(nullptr, nullptr, 0);
            if (onState_) onState_(lastGen, false);
        } catch (...) {
            logWarn("TTS synthesis unknown error");
            PlaySoundW(nullptr, nullptr, 0);
            if (onState_) onState_(lastGen, false);
        }
    }

    PlaySoundW(nullptr, nullptr, 0);
    synth.Close();
    uninit_apartment();
}

} // namespace hoverdict
