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
#include <deque>
#include <memory>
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

// Lightweight WinMM streaming PCM player (runs strictly on TtsEngine's dedicated worker thread).
// Begins playback on the very first decoded PCM chunk (~600ms TTFA) and halts cleanly in <10ms on cancel.
class WaveOutPcmStreamer {
public:
    ~WaveOutPcmStreamer() { close(true); }

    bool pushChunk(const uint8_t* data, size_t len, uint32_t sampleRate) {
        if (!data || len < 2) return true;
        if (!hwo_ && !open(sampleRate)) return false;
        reclaimDone();

        auto buf = std::make_unique<ChunkBuf>();
        buf->pcm.assign(data, data + (len & ~size_t(1)));
        buf->hdr.lpData = reinterpret_cast<LPSTR>(buf->pcm.data());
        buf->hdr.dwBufferLength = static_cast<DWORD>(buf->pcm.size());
        if (waveOutPrepareHeader(hwo_, &buf->hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            return false;
        }
        if (waveOutWrite(hwo_, &buf->hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            waveOutUnprepareHeader(hwo_, &buf->hdr, sizeof(WAVEHDR));
            return false;
        }
        active_.push_back(std::move(buf));
        return true;
    }

    void drainOrAbort(const std::function<bool()>& isCancelled) {
        if (!hwo_) return;
        while (!active_.empty()) {
            reclaimDone();
            if (active_.empty()) break;
            if (isCancelled && isCancelled()) {
                close(true);
                return;
            }
            if (doneEvent_) WaitForSingleObject(doneEvent_, 20);
            else Sleep(15);
        }
        close(false);
    }

    void abortImmediate() { close(true); }
    bool started() const { return hwo_ != nullptr; }

private:
    struct ChunkBuf {
        WAVEHDR hdr{};
        std::vector<uint8_t> pcm;
    };

    bool open(uint32_t sampleRate) {
        if (sampleRate < 8000u || sampleRate > 96000u) sampleRate = 24000u;
        doneEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        WAVEFORMATEX wfx{};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 1;
        wfx.nSamplesPerSec = sampleRate;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = 2;
        wfx.nAvgBytesPerSec = sampleRate * 2u;
        MMRESULT mr = waveOutOpen(&hwo_, WAVE_MAPPER, &wfx,
                                  reinterpret_cast<DWORD_PTR>(doneEvent_), 0,
                                  doneEvent_ ? CALLBACK_EVENT : CALLBACK_NULL);
        if (mr != MMSYSERR_NOERROR) {
            hwo_ = nullptr;
            if (doneEvent_) { CloseHandle(doneEvent_); doneEvent_ = nullptr; }
            return false;
        }
        return true;
    }

    void reclaimDone() {
        while (!active_.empty() && (active_.front()->hdr.dwFlags & WHDR_DONE)) {
            waveOutUnprepareHeader(hwo_, &active_.front()->hdr, sizeof(WAVEHDR));
            active_.pop_front();
        }
    }

    void close(bool resetFirst) {
        if (hwo_) {
            if (resetFirst) waveOutReset(hwo_);
            for (auto& b : active_) {
                waveOutUnprepareHeader(hwo_, &b->hdr, sizeof(WAVEHDR));
            }
            active_.clear();
            waveOutClose(hwo_);
            hwo_ = nullptr;
        }
        if (doneEvent_) {
            CloseHandle(doneEvent_);
            doneEvent_ = nullptr;
        }
    }

    HWAVEOUT hwo_ = nullptr;
    HANDLE doneEvent_ = nullptr;
    std::deque<std::unique_ptr<ChunkBuf>> active_;
};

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
        if (activeCancel_) activeCancel_->store(true, std::memory_order_release);
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void TtsEngine::updateConfig(const std::string& accent, const std::string& voiceHint) {
    std::lock_guard<std::mutex> lock(mu_);
    accent_ = accent;
    voiceHint_ = voiceHint;
}

void TtsEngine::updateCloudConfig(const TtsCloudConfig& cloudCfg) {
    std::lock_guard<std::mutex> lock(mu_);
    cloudCfg_ = cloudCfg;
}

uint64_t TtsEngine::speakAsync(const std::string& text) {
    if (text.empty()) return 0;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return 0;
        pendingText_ = text;
        gen = ++pendingGen_;
        if (activeCancel_) activeCancel_->store(true, std::memory_order_release);
        activeCancel_ = std::make_shared<std::atomic<bool>>(false);
        if (!worker_.joinable()) {
            worker_ = std::thread([this]() { workerLoop(); });
        }
    }
    // Never call PlaySoundW/waveOut on the UI thread; worker wakes immediately and cancels any active sound
    cv_.notify_one();
    return gen;
}

void TtsEngine::cancelPlayback() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_ || !worker_.joinable()) return;
        pendingText_.clear();
        ++pendingGen_;
        if (activeCancel_) activeCancel_->store(true, std::memory_order_release);
    }
    cv_.notify_one();
}

void TtsEngine::workerLoop() {
    init_apartment(apartment_type::multi_threaded);

    SpeechSynthesizer synth{ nullptr };
    bool synthInitAttempted = false;
    winrt::Windows::Foundation::Collections::IVectorView<VoiceInformation> voices{ nullptr };

    auto ensureWinRtSynth = [&]() -> bool {
        if (synth) return true;
        if (synthInitAttempted) return false;
        synthInitAttempted = true;
        try {
            synth = SpeechSynthesizer();
            voices = SpeechSynthesizer::AllVoices();
            return true;
        } catch (...) {
            logWarn("WinRT SpeechSynthesizer unavailable");
            return false;
        }
    };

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

    auto selectVoice = [&](const std::string& accent, const std::string& hint, const std::wstring& langPrefix) {
        if (!synth || !voices) return;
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
        TtsCloudConfig cloudSnap;
        std::shared_ptr<std::atomic<bool>> cancelSnap;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [&]() { return !running_ || pendingGen_ != lastGen; });
            if (!running_) break;
            lastGen = pendingGen_;
            text = std::move(pendingText_);
            pendingText_.clear();
            accent = accent_;
            hint = voiceHint_;
            cloudSnap = cloudCfg_;
            cancelSnap = activeCancel_;
        }

        if (text.empty()) {
            PlaySoundW(nullptr, nullptr, 0);
            continue;
        }

        auto isSuperseded = [&]() {
            if (cancelSnap && cancelSnap->load(std::memory_order_acquire)) return true;
            std::lock_guard<std::mutex> lock(mu_);
            return !running_ || pendingGen_ != lastGen;
        };

        // 1. Try Cloud Neural TTS (streaming raw PCM w/ ~600ms TTFA + 0ms disk cache) when enabled
        if (cloudSnap.isUsable()) {
            WaveOutPcmStreamer streamer;
            bool signaledSpeaking = false;
            auto onChunk = [&](const uint8_t* pcm, size_t len, uint32_t sr) -> bool {
                if (isSuperseded()) return false;
                if (!streamer.pushChunk(pcm, len, sr)) return false;
                if (!signaledSpeaking) {
                    signaledSpeaking = true;
                    if (onState_) onState_(lastGen, true);
                }
                return true;
            };

            TtsStreamResult cloudRes = synthesizeCloudTtsStream(cloudSnap, text, onChunk, cancelSnap.get());
            if (cloudRes.ok && !isSuperseded()) {
                streamer.drainOrAbort(isSuperseded);
                if (signaledSpeaking && onState_) onState_(lastGen, false);
                logInfo(std::string("Cloud TTS OK (") + cloudSnap.model +
                        (cloudRes.fromCache ? ", cache 0ms)" :
                            (", TTFA=" + std::to_string(static_cast<int>(cloudRes.ttfaMs)) +
                             "ms total=" + std::to_string(static_cast<int>(cloudRes.totalMs)) + "ms)")));
                continue;
            }
            streamer.abortImmediate();
            if (signaledSpeaking && onState_) onState_(lastGen, false);
            if (isSuperseded() || cloudRes.cancelled) continue;
            logWarn("Cloud TTS failed (" + cloudRes.error + "); falling back to Windows TTS");
        }

        // 2. Local WinRT SpeechSynthesizer (primary when System TTS selected, automatic fallback if Cloud TTS fails)
        if (!ensureWinRtSynth()) {
            if (onState_) onState_(lastGen, false);
            continue;
        }

        std::wstring langPrefix = detectTtsLangPrefix(text);
        if (accent != lastAccent || hint != lastHint || langPrefix != lastLangPrefix) {
            selectVoice(accent, hint, langPrefix);
            lastAccent = accent;
            lastHint = hint;
            lastLangPrefix = langPrefix;
        }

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
                if (PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr,
                               SND_MEMORY | SND_ASYNC | SND_NODEFAULT)) {
                    {
                        std::unique_lock<std::mutex> lock(mu_);
                        cv_.wait_for(lock, std::chrono::milliseconds(durationMs),
                                     [&]() { return !running_ || pendingGen_ != lastGen; });
                    }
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
    if (synth) synth.Close();
    uninit_apartment();
}

} // namespace hoverdict
