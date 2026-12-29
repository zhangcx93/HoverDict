#include "audio/tts_engine.h"
#include "common/cancel_signal.h"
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

TtsEngine::TtsEngine() : localRuntime_(std::make_shared<LocalTtsRuntime>()) {}
TtsEngine::~TtsEngine() { stop(); }

void TtsEngine::start(StateCallback onStateChanged) {
    stop();
    std::lock_guard<std::mutex> lock(mu_);
    onState_ = std::move(onStateChanged);
    processedGen_ = pendingGen_;
    unloadLocalRequested_ = false;
    idleUnloadCheckNowMs_ = 0;
    workerActive_ = false;
    running_ = true;
    // Lazy initialization: defer worker thread + WinRT SpeechSynthesizer creation until the
    // first speakAsync() call so standby consumes 0 threads and 0 audio subsystem resources.
}

void TtsEngine::stop() {
    std::thread toJoin;
    std::shared_ptr<std::atomic<bool>> cancelToSignal;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (localRuntime_) localRuntime_->requestAbort();
        running_ = false;
        workerActive_ = false;
        pendingText_.clear();
        pendingLangHint_.clear();
        unloadLocalRequested_ = false;
        idleUnloadCheckNowMs_ = 0;
        ++pendingGen_;
        processedGen_ = pendingGen_;
        cancelToSignal = activeCancel_;
        if (cancelToSignal) cancelToSignal->store(true, std::memory_order_release);
        toJoin = std::move(worker_);
    }
    if (cancelToSignal) signalCancel(*cancelToSignal);
    cv_.notify_all();
    if (toJoin.joinable()) toJoin.join();
    if (localRuntime_) localRuntime_->stopImmediate();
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

void TtsEngine::updateLocalConfig(const TtsLocalConfig& localCfg) {
    bool needUnload = false;
    bool stopDirect = false;
    std::thread retired;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const bool targetChanged = !localCfg_.sameRuntimeTarget(localCfg);
        localCfg_ = localCfg;
        if (targetChanged && localRuntime_ && localRuntime_->isRunning()) {
            localRuntime_->requestAbort();
            if (running_) {
                unloadLocalRequested_ = true;
                needUnload = true;
                if (!workerActive_) {
                    retired = std::move(worker_);
                    worker_ = std::thread([this]() { workerLoop(); });
                    workerActive_ = true;
                }
            } else {
                stopDirect = true;
            }
        }
    }
    if (needUnload) cv_.notify_one();
    if (retired.joinable()) retired.join();
    if (stopDirect && localRuntime_) localRuntime_->stopImmediate();
}

void TtsEngine::checkLocalIdleUnload(uint64_t nowMs, uint64_t idleTimeoutMs) {
    if (!localRuntime_ ||
        !localRuntime_->shouldUnloadForIdle(nowMs, idleTimeoutMs) ||
        !localRuntime_->isRunning()) {
        return;
    }
    bool notify = false;
    std::thread retired;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (running_) {
            idleUnloadCheckNowMs_ = nowMs;
            idleUnloadTimeoutMs_ = idleTimeoutMs;
            notify = true;
            if (!workerActive_) {
                retired = std::move(worker_);
                worker_ = std::thread([this]() { workerLoop(); });
                workerActive_ = true;
            }
        }
    }
    if (notify) cv_.notify_one();
    if (retired.joinable()) retired.join();
}

void TtsEngine::unloadLocalRuntimeAsync() {
    if (!localRuntime_ || !localRuntime_->isRunning()) return;
    bool notify = false;
    bool stopDirect = false;
    std::thread retired;
    {
        std::lock_guard<std::mutex> lock(mu_);
        localRuntime_->requestAbort();
        if (running_) {
            unloadLocalRequested_ = true;
            notify = true;
            if (!workerActive_) {
                retired = std::move(worker_);
                worker_ = std::thread([this]() { workerLoop(); });
                workerActive_ = true;
            }
        } else {
            stopDirect = true;
        }
    }
    if (notify) cv_.notify_one();
    if (retired.joinable()) retired.join();
    if (stopDirect && localRuntime_) localRuntime_->stopImmediate();
}

void TtsEngine::unloadLocalRuntimeBlocking() {
    if (localRuntime_) localRuntime_->stopImmediate();
}

bool TtsEngine::isLocalRuntimeRunning() const {
    return localRuntime_ && localRuntime_->isRunning();
}

uint64_t TtsEngine::speakAsync(const std::string& text, const std::string& langHint) {
    if (text.empty()) return 0;
    uint64_t gen = 0;
    std::thread retired;
    std::shared_ptr<std::atomic<bool>> cancelToSignal;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return 0;
        pendingText_ = text;
        pendingLangHint_ = langHint;
        gen = ++pendingGen_;
        cancelToSignal = activeCancel_;
        if (cancelToSignal) cancelToSignal->store(true, std::memory_order_release);
        activeCancel_ = std::make_shared<std::atomic<bool>>(false);
        if (!workerActive_) {
            retired = std::move(worker_);
            worker_ = std::thread([this]() { workerLoop(); });
            workerActive_ = true;
        }
    }
    if (cancelToSignal) signalCancel(*cancelToSignal);
    // Never call PlaySoundW/waveOut on the UI thread; worker wakes immediately and cancels any active sound
    cv_.notify_one();
    if (retired.joinable()) retired.join();
    return gen;
}

void TtsEngine::cancelPlayback() {
    std::shared_ptr<std::atomic<bool>> cancelToSignal;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return;
        pendingText_.clear();
        pendingLangHint_.clear();
        ++pendingGen_;
        if (!workerActive_) {
            processedGen_ = pendingGen_;
            return;
        }
        cancelToSignal = activeCancel_;
        if (cancelToSignal) cancelToSignal->store(true, std::memory_order_release);
    }
    if (cancelToSignal) signalCancel(*cancelToSignal);
    cv_.notify_one();
}

void TtsEngine::workerLoop() {
    init_apartment(apartment_type::multi_threaded);
    {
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

    auto selectVoice = [&](const std::string& hint,
                           const std::wstring& targetBcp47,
                           const std::wstring& langPrefix) {
        if (!synth || !voices) return;
        try {
            const bool isEn = (langPrefix == L"en");
            std::wstring hintW = isEn ? utf8ToWide(toLowerAscii(hint)) : L"";
            VoiceInformation best{ nullptr };
            VoiceInformation exactMatch{ nullptr };
            VoiceInformation prefixMatch{ nullptr };
            VoiceInformation anyEn{ nullptr };

            for (const auto& v : voices) {
                std::wstring lang = v.Language().c_str();
                std::wstring name = v.DisplayName().c_str();
                if (!hintW.empty() && lang.size() >= langPrefix.size() &&
                    _wcsnicmp(lang.c_str(), langPrefix.c_str(), langPrefix.size()) == 0) {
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
                if (_wcsicmp(lang.c_str(), targetBcp47.c_str()) == 0) {
                    if (!exactMatch || hasAny({ L"Aria", L"Jenny", L"Zira", L"Yaoyao", L"Xiaoxiao",
                                                L"Hanhan", L"Haruka", L"Nanami", L"Ayumi", L"Heami", L"SunHi" })) {
                        exactMatch = v;
                    }
                } else if (lang.size() >= langPrefix.size() &&
                           _wcsnicmp(lang.c_str(), langPrefix.c_str(), langPrefix.size()) == 0) {
                    if (!prefixMatch || hasAny({ L"Yaoyao", L"Huihui", L"Haruka", L"Heami" })) prefixMatch = v;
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

    std::string lastAccent, lastHint;
    std::wstring lastTargetBcp47;
    bool retiredOnIdle = false;

    while (true) {
        uint64_t curGen = 0;
        StateCallback stateCb;
        std::string text, langHint;
        std::string accent, hint;
        TtsCloudConfig cloudSnap;
        TtsLocalConfig localSnap;
        std::shared_ptr<std::atomic<bool>> cancelSnap;
        bool doUnloadLocal = false;
        uint64_t idleCheckNowMs = 0;
        uint64_t idleCheckTimeoutMs = LocalTtsRuntime::kDefaultIdleUnloadMs;
        bool hasSpeakEvent = false;
        {
            std::unique_lock<std::mutex> lock(mu_);
            auto pred = [&]() {
                return !running_ || pendingGen_ != processedGen_ ||
                       unloadLocalRequested_ || idleUnloadCheckNowMs_ != 0;
            };
            if (!cv_.wait_for(lock, std::chrono::milliseconds(25000), pred)) {
                if (running_ && pendingGen_ == processedGen_ &&
                    !unloadLocalRequested_ && idleUnloadCheckNowMs_ == 0) {
                    workerActive_ = false;
                    retiredOnIdle = true;
                    break;
                }
            }
            if (!running_) {
                workerActive_ = false;
                break;
            }
            doUnloadLocal = unloadLocalRequested_;
            unloadLocalRequested_ = false;
            idleCheckNowMs = idleUnloadCheckNowMs_;
            idleCheckTimeoutMs = idleUnloadTimeoutMs_;
            idleUnloadCheckNowMs_ = 0;
            if (pendingGen_ != processedGen_) {
                hasSpeakEvent = true;
                processedGen_ = pendingGen_;
                curGen = processedGen_;
                stateCb = onState_;
                text = std::move(pendingText_);
                langHint = std::move(pendingLangHint_);
                pendingText_.clear();
                pendingLangHint_.clear();
                accent = accent_;
                hint = voiceHint_;
                cloudSnap = cloudCfg_;
                localSnap = localCfg_;
                cancelSnap = activeCancel_;
            }
        }

        if (doUnloadLocal && localRuntime_) {
            localRuntime_->stopImmediate();
        } else if (idleCheckNowMs != 0 && localRuntime_) {
            localRuntime_->unloadIfIdle(idleCheckNowMs, idleCheckTimeoutMs);
        }
        if (!hasSpeakEvent) continue;

        if (text.empty()) {
            PlaySoundW(nullptr, nullptr, 0);
            continue;
        }

        auto isSuperseded = [&]() {
            if (cancelSnap && cancelSnap->load(std::memory_order_acquire)) return true;
            std::lock_guard<std::mutex> lock(mu_);
            return !running_ || pendingGen_ != curGen;
        };

        auto streamPcmPlayback = [&](const std::function<TtsStreamResult(TtsPcmChunkCallback)>& synthFn,
                                     const char* kindLabel,
                                     const std::string& modelLabel) -> bool {
            WaveOutPcmStreamer streamer;
            bool signaledSpeaking = false;
            auto onChunk = [&](const uint8_t* pcm, size_t len, uint32_t sr) -> bool {
                if (isSuperseded()) return false;
                if (!streamer.pushChunk(pcm, len, sr)) return false;
                if (!signaledSpeaking) {
                    signaledSpeaking = true;
                    if (stateCb) stateCb(curGen, true);
                }
                return true;
            };

            TtsStreamResult res = synthFn(onChunk);
            if (res.ok && !isSuperseded()) {
                streamer.drainOrAbort(isSuperseded);
                if (stateCb) stateCb(curGen, false);
                logInfo(std::string(kindLabel) + " OK (" + modelLabel +
                        (res.fromCache ? ", cache 0ms)" :
                            (", TTFA=" + std::to_string(static_cast<int>(res.ttfaMs)) +
                             "ms total=" + std::to_string(static_cast<int>(res.totalMs)) + "ms)")));
                return true;
            }
            streamer.abortImmediate();
            if (isSuperseded() || res.cancelled) {
                if (stateCb) stateCb(curGen, false);
                return true;
            }
            if (signaledSpeaking && stateCb) stateCb(curGen, false);
            if (res.unsupportedLanguage) {
                logInfo(std::string(kindLabel) + " (" + modelLabel +
                        ") skipped unsupported script; using Windows TTS");
            } else {
                logWarn(std::string(kindLabel) + " failed (" + res.error + "); falling back to Windows TTS");
            }
            return false;
        };

        // 1. Cloud Neural TTS (strictly when Cloud API provider + Cloud Neural TTS enabled)
        if (cloudSnap.isUsable()) {
            if (streamPcmPlayback(
                    [&](TtsPcmChunkCallback cb) {
                        return synthesizeCloudTtsStream(cloudSnap, text, std::move(cb), cancelSnap.get(), "", langHint);
                    },
                    "Cloud TTS", cloudSnap.model)) {
                continue;
            }
        } else if (localSnap.isUsable() && localRuntime_) {
            // 2. Local Neural TTS (strictly when Built-in Local provider + local TTS model selected)
            if (streamPcmPlayback(
                    [&](TtsPcmChunkCallback cb) {
                        return localRuntime_->synthesizeStream(localSnap, text, std::move(cb), cancelSnap.get(), "", langHint);
                    },
                    "Local TTS", localSnap.displayName)) {
                continue;
            }
        }

        // 2. Local WinRT SpeechSynthesizer (primary when System TTS selected, automatic fallback if Cloud TTS fails)
        if (!ensureWinRtSynth()) {
            if (stateCb) stateCb(curGen, false);
            continue;
        }

        const TtsLanguageInfo resolvedLang = resolveTtsLanguage(text, langHint, accent);
        const std::wstring targetBcp47 = utf8ToWide(resolvedLang.bcp47);
        const std::wstring langPrefix = utf8ToWide(resolvedLang.langPrefix);
        if (accent != lastAccent || hint != lastHint || targetBcp47 != lastTargetBcp47) {
            selectVoice(hint, targetBcp47, langPrefix);
            lastAccent = accent;
            lastHint = hint;
            lastTargetBcp47 = targetBcp47;
        }

        try {
            std::wstring wtext = utf8ToWide(text);
            SpeechSynthesisStream stream = synth.SynthesizeTextToStreamAsync(wtext).get();
            if (isSuperseded()) {
                stream.Close();
                if (stateCb) stateCb(curGen, false);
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
                    if (stateCb) stateCb(curGen, false);
                    continue;
                }

                int durationMs = computeWavDurationMs(wav);
                if (stateCb) stateCb(curGen, true);
                if (PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr,
                               SND_MEMORY | SND_ASYNC | SND_NODEFAULT)) {
                    {
                        std::unique_lock<std::mutex> lock(mu_);
                        cv_.wait_for(lock, std::chrono::milliseconds(durationMs),
                                     [&]() { return !running_ || pendingGen_ != curGen; });
                    }
                    PlaySoundW(nullptr, nullptr, 0);
                }
                if (stateCb) stateCb(curGen, false);
            } else {
                stream.Close();
                if (stateCb) stateCb(curGen, false);
            }
        } catch (const hresult_error& e) {
            logWarn("TTS synthesis error: " + wideToUtf8(std::wstring(e.message().c_str())));
            PlaySoundW(nullptr, nullptr, 0);
            if (stateCb) stateCb(curGen, false);
        } catch (...) {
            logWarn("TTS synthesis unknown error");
            PlaySoundW(nullptr, nullptr, 0);
            if (stateCb) stateCb(curGen, false);
        }
    }

    if (!retiredOnIdle) PlaySoundW(nullptr, nullptr, 0);
    voices = nullptr;
    if (synth) {
        try { synth.Close(); } catch (...) {}
        synth = nullptr;
    }
    } // Release all WinRT COM smart pointers strictly before CoUninitialize()
    uninit_apartment();
}

} // namespace hoverdict
