#include "audio/tts_engine.h"
#include "common/cancel_signal.h"
#include "common/log.h"
#include "common/utf8.h"

#include <windows.h>
#include <mmsystem.h>
#include <objbase.h>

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

    bool pushChunk(const uint8_t* data, size_t len, uint32_t sampleRate,
                   const std::atomic<bool>* cancelFlag = nullptr) {
        if (!data || len < 2) return true;
        if (!hwo_ && !open(sampleRate, cancelFlag)) return false;
        reclaimDone();

        auto buf = std::make_unique<ChunkBuf>();
        buf->pcm.assign(data, data + (len & ~size_t(1)));
        buf->hdr.lpData = reinterpret_cast<LPSTR>(buf->pcm.data());
        buf->hdr.dwBufferLength = static_cast<DWORD>(buf->pcm.size());
        MMRESULT mr = waveOutPrepareHeader(hwo_, &buf->hdr, sizeof(WAVEHDR));
        if (mr != MMSYSERR_NOERROR) {
            lastError_ = mr;
            return false;
        }
        mr = waveOutWrite(hwo_, &buf->hdr, sizeof(WAVEHDR));
        if (mr != MMSYSERR_NOERROR) {
            waveOutUnprepareHeader(hwo_, &buf->hdr, sizeof(WAVEHDR));
            lastError_ = mr;
            return false;
        }
        active_.push_back(std::move(buf));
        return true;
    }

    void drainOrAbort(const std::function<bool()>& isCancelled,
                      const std::atomic<bool>* cancelFlag = nullptr) {
        if (!hwo_) return;
        ScopedCancelWatch cancelWatch(cancelFlag, [ev = doneEvent_]() {
            if (ev) SetEvent(ev);
        });
        while (!active_.empty()) {
            reclaimDone();
            if (active_.empty()) break;
            if (isCancelled && isCancelled()) {
                close(true);
                return;
            }
            if (doneEvent_) WaitForSingleObject(doneEvent_, 25);
            else Sleep(15);
        }
        close(false);
    }

    void abortImmediate() { close(true); }
    bool started() const { return hwo_ != nullptr; }
    bool hasDeviceError() const { return lastError_ != MMSYSERR_NOERROR; }
    std::string errorMessage() const {
        if (lastError_ == MMSYSERR_NOERROR) return {};
        return "Audio output error (WinMM code " + std::to_string(lastError_) + ")";
    }

private:
    struct ChunkBuf {
        WAVEHDR hdr{};
        std::vector<uint8_t> pcm;
    };

    bool open(uint32_t sampleRate, const std::atomic<bool>* cancelFlag) {
        if (sampleRate < 8000u || sampleRate > 96000u) sampleRate = 24000u;
        doneEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        WAVEFORMATEX wfx{};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 1;
        wfx.nSamplesPerSec = sampleRate;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = 2;
        wfx.nAvgBytesPerSec = sampleRate * 2u;
        MMRESULT mr = MMSYSERR_NOERROR;
        for (int attempt = 0; attempt < 2; ++attempt) {
            mr = waveOutOpen(&hwo_, WAVE_MAPPER, &wfx,
                             reinterpret_cast<DWORD_PTR>(doneEvent_), 0,
                             doneEvent_ ? CALLBACK_EVENT : CALLBACK_NULL);
            if (mr == MMSYSERR_NOERROR) {
                lastError_ = MMSYSERR_NOERROR;
                return true;
            }
            hwo_ = nullptr;
            if (mr != MMSYSERR_ALLOCATED || attempt > 0 ||
                (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                break;
            }
            Sleep(25);
        }
        lastError_ = mr;
        if (doneEvent_) { CloseHandle(doneEvent_); doneEvent_ = nullptr; }
        return false;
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
            const uint64_t waitEnd = GetTickCount64() + 150ULL;
            for (auto& b : active_) {
                MMRESULT ur = waveOutUnprepareHeader(hwo_, &b->hdr, sizeof(WAVEHDR));
                while (ur == WAVERR_STILLPLAYING && GetTickCount64() < waitEnd) {
                    if (doneEvent_) WaitForSingleObject(doneEvent_, 10);
                    else Sleep(5);
                    ur = waveOutUnprepareHeader(hwo_, &b->hdr, sizeof(WAVEHDR));
                }
            }
            active_.clear();
            MMRESULT cr = waveOutClose(hwo_);
            while (cr == WAVERR_STILLPLAYING && GetTickCount64() < waitEnd) {
                if (doneEvent_) WaitForSingleObject(doneEvent_, 10);
                else Sleep(5);
                cr = waveOutClose(hwo_);
            }
            hwo_ = nullptr;
        }
        if (doneEvent_) {
            CloseHandle(doneEvent_);
            doneEvent_ = nullptr;
        }
    }

    HWAVEOUT hwo_ = nullptr;
    HANDLE doneEvent_ = nullptr;
    MMRESULT lastError_ = MMSYSERR_NOERROR;
    std::deque<std::unique_ptr<ChunkBuf>> active_;
};

} // namespace

std::vector<SystemTtsVoiceInfo> enumerateSystemTtsVoices() {
    std::vector<SystemTtsVoiceInfo> out;
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didInit = (hr == S_OK || hr == S_FALSE);
    try {
        auto all = SpeechSynthesizer::AllVoices();
        for (const auto& v : all) {
            SystemTtsVoiceInfo info;
            info.id = wideToUtf8(std::wstring(v.Id().c_str()));
            info.displayName = wideToUtf8(std::wstring(v.DisplayName().c_str()));
            info.language = wideToUtf8(std::wstring(v.Language().c_str()));
            info.gender = (v.Gender() == VoiceGender::Female) ? "Female" : "Male";
            if (!info.id.empty() || !info.displayName.empty()) {
                out.push_back(std::move(info));
            }
        }
    } catch (...) {
        logWarn("enumerateSystemTtsVoices: WinRT SpeechSynthesizer::AllVoices failed");
    }
    if (didInit) CoUninitialize();

    std::sort(out.begin(), out.end(), [](const SystemTtsVoiceInfo& a, const SystemTtsVoiceInfo& b) {
        const std::string la = toLowerAscii(a.language);
        const std::string lb = toLowerAscii(b.language);
        if (la != lb) return la < lb;
        return toLowerAscii(a.displayName) < toLowerAscii(b.displayName);
    });
    return out;
}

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
        pendingIsPreview_ = false;
        pendingPreviewReq_ = {};
        pendingPreviewCb_ = nullptr;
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

void TtsEngine::updateConfig(const std::string& accent, const std::string& voiceHint,
                             double speed, double pitch) {
    std::lock_guard<std::mutex> lock(mu_);
    accent_ = accent;
    voiceHint_ = voiceHint;
    systemSpeed_ = std::clamp(speed, 0.5, 2.0);
    systemPitch_ = std::clamp(pitch, 0.5, 2.0);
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
        pendingIsPreview_ = false;
        pendingPreviewReq_ = {};
        pendingPreviewCb_ = nullptr;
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

uint64_t TtsEngine::previewAsync(const TtsPreviewRequest& req, PreviewCallback onPreviewState) {
    if (trimAscii(req.text).empty()) return 0;
    uint64_t gen = 0;
    std::thread retired;
    std::shared_ptr<std::atomic<bool>> cancelToSignal;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return 0;
        pendingText_ = req.text;
        pendingLangHint_ = req.langHint;
        pendingIsPreview_ = true;
        pendingPreviewReq_ = req;
        pendingPreviewCb_ = std::move(onPreviewState);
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
        pendingIsPreview_ = false;
        pendingPreviewReq_ = {};
        pendingPreviewCb_ = nullptr;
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
                           const std::wstring& langPrefix,
                           bool exactPreview) {
        if (!synth || !voices) return;
        try {
            const std::string trimmedHint = trimAscii(hint);
            const std::wstring hintLowW = utf8ToWide(toLowerAscii(trimmedHint));
            VoiceInformation exactIdMatch{ nullptr };
            VoiceInformation best{ nullptr };
            VoiceInformation exactMatch{ nullptr };
            VoiceInformation prefixMatch{ nullptr };
            VoiceInformation anyEn{ nullptr };

            for (const auto& v : voices) {
                std::wstring lang = v.Language().c_str();
                std::wstring name = v.DisplayName().c_str();
                std::wstring vid = v.Id().c_str();
                const bool langMatches = lang.size() >= langPrefix.size() &&
                    _wcsnicmp(lang.c_str(), langPrefix.c_str(), langPrefix.size()) == 0;
                if (!hintLowW.empty()) {
                    const std::wstring lowId = utf8ToWide(toLowerAscii(wideToUtf8(vid)));
                    const std::wstring lowName = utf8ToWide(toLowerAscii(wideToUtf8(name)));
                    if (lowId == hintLowW || (exactPreview && lowName == hintLowW)) {
                        if (exactPreview || langMatches) {
                            exactIdMatch = v;
                            break;
                        }
                    }
                    if (!best && (exactPreview || langMatches) &&
                        (lowName.find(hintLowW) != std::wstring::npos || lowId.find(hintLowW) != std::wstring::npos)) {
                        best = v;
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
                } else if (langMatches) {
                    if (!prefixMatch || hasAny({ L"Yaoyao", L"Huihui", L"Haruka", L"Heami" })) prefixMatch = v;
                }
                if (lang.size() >= 2 && _wcsnicmp(lang.c_str(), L"en", 2) == 0 && !anyEn) {
                    anyEn = v;
                }
            }
            if (exactIdMatch) synth.Voice(exactIdMatch);
            else if (best) synth.Voice(best);
            else if (exactMatch) synth.Voice(exactMatch);
            else if (prefixMatch) synth.Voice(prefixMatch);
            else if (anyEn) synth.Voice(anyEn);
        } catch (...) {}
    };

    std::string lastAccent, lastHint;
    std::wstring lastTargetBcp47;
    bool lastExactPreview = false;
    bool retiredOnIdle = false;

    while (true) {
        uint64_t curGen = 0;
        StateCallback stateCb;
        PreviewCallback previewCb;
        bool isPreview = false;
        TtsPreviewRequest previewReq;
        std::string text, langHint;
        std::string accent, hint;
        double sysSpeed = 1.0, sysPitch = 1.0;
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
                isPreview = pendingIsPreview_;
                previewReq = std::move(pendingPreviewReq_);
                previewCb = std::move(pendingPreviewCb_);
                pendingIsPreview_ = false;
                pendingPreviewReq_ = {};
                pendingPreviewCb_ = nullptr;
                text = std::move(pendingText_);
                langHint = std::move(pendingLangHint_);
                pendingText_.clear();
                pendingLangHint_.clear();
                accent = isPreview ? previewReq.accent : accent_;
                hint = isPreview ? previewReq.systemVoiceId : voiceHint_;
                sysSpeed = isPreview ? std::clamp(previewReq.systemSpeed, 0.5, 2.0) : systemSpeed_;
                sysPitch = isPreview ? std::clamp(previewReq.systemPitch, 0.5, 2.0) : systemPitch_;
                cloudSnap = isPreview ? previewReq.cloudCfg : cloudCfg_;
                localSnap = isPreview ? previewReq.localCfg : localCfg_;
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

        auto emitPlaybackState = [&](bool playing, bool loading = false, const std::string& err = {}) {
            if (isPreview) {
                if (previewCb) previewCb(curGen, playing, loading, err);
            } else if (stateCb) {
                stateCb(curGen, playing);
            }
        };

        auto streamPcmPlayback = [&](const std::function<TtsStreamResult(TtsPcmChunkCallback)>& synthFn,
                                     const char* kindLabel,
                                     const std::string& modelLabel) -> bool {
            if (isPreview) emitPlaybackState(false, true);
            WaveOutPcmStreamer streamer;
            bool signaledSpeaking = false;
            auto onChunk = [&](const uint8_t* pcm, size_t len, uint32_t sr) -> bool {
                if (isSuperseded()) return false;
                if (!streamer.pushChunk(pcm, len, sr, cancelSnap.get())) return false;
                if (!signaledSpeaking) {
                    signaledSpeaking = true;
                    emitPlaybackState(true, false);
                }
                return true;
            };

            TtsStreamResult res = synthFn(onChunk);
            if (res.ok && !isSuperseded() && !streamer.hasDeviceError()) {
                streamer.drainOrAbort(isSuperseded, cancelSnap.get());
                emitPlaybackState(false, false);
                logInfo(std::string(kindLabel) + " OK (" + modelLabel +
                        (res.fromCache ? ", cache 0ms)" :
                            (", TTFA=" + std::to_string(static_cast<int>(res.ttfaMs)) +
                             "ms total=" + std::to_string(static_cast<int>(res.totalMs)) + "ms)")));
                return true;
            }
            const bool audioErr = streamer.hasDeviceError();
            const std::string audioErrMsg = audioErr ? streamer.errorMessage() : std::string{};
            streamer.abortImmediate();
            if (isSuperseded() || (!audioErr && res.cancelled)) {
                emitPlaybackState(false, false);
                return true;
            }
            const std::string err = audioErr ? audioErrMsg
                : (res.error.empty() ? "Preview synthesis failed" : res.error);
            if (isPreview) {
                logWarn(std::string(kindLabel) + " failed (" + modelLabel + "): " + err);
                emitPlaybackState(false, false, err);
                return true; // Never silently fall back to OS voice during Cloud/Local trial playback!
            }
            if (signaledSpeaking && stateCb) stateCb(curGen, false);
            if (res.unsupportedLanguage) {
                logInfo(std::string(kindLabel) + " (" + modelLabel +
                        ") skipped unsupported script; using Windows TTS");
            } else {
                logWarn(std::string(kindLabel) + " failed (" + err + "); falling back to Windows TTS");
            }
            return false;
        };

        if (isPreview) {
            if (previewReq.engine == TtsPreviewRequest::Engine::Cloud) {
                if (!cloudSnap.isUsable()) {
                    emitPlaybackState(false, false, cloudSnap.apiKey.empty() && !cloudSnap.allowEmptyApiKey
                        ? "Enter an API key first to preview this cloud voice"
                        : "Cloud TTS endpoint or model is not configured");
                    continue;
                }
                streamPcmPlayback(
                    [&](TtsPcmChunkCallback cb) {
                        return synthesizeCloudTtsStream(cloudSnap, text, std::move(cb), cancelSnap.get(), "", langHint);
                    },
                    "Cloud TTS Preview", cloudSnap.model);
                continue;
            }
            if (previewReq.engine == TtsPreviewRequest::Engine::Local) {
                if (!localSnap.isUsable() || !localRuntime_) {
                    emitPlaybackState(false, false, "Local neural TTS model is not installed");
                    continue;
                }
                streamPcmPlayback(
                    [&](TtsPcmChunkCallback cb) {
                        return localRuntime_->synthesizeStream(localSnap, text, std::move(cb), cancelSnap.get(), "", langHint);
                    },
                    "Local TTS Preview", localSnap.displayName);
                continue;
            }
        } else {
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
        }

        // 2. Local WinRT SpeechSynthesizer (primary when System TTS selected, automatic fallback if Cloud TTS fails)
        if (!ensureWinRtSynth()) {
            emitPlaybackState(false, false, isPreview ? "Windows SpeechSynthesizer unavailable" : "");
            continue;
        }

        const TtsLanguageInfo resolvedLang = resolveTtsLanguage(text, langHint, accent);
        const std::wstring targetBcp47 = utf8ToWide(resolvedLang.bcp47);
        const std::wstring langPrefix = utf8ToWide(resolvedLang.langPrefix);
        if (accent != lastAccent || hint != lastHint || targetBcp47 != lastTargetBcp47 || isPreview != lastExactPreview) {
            selectVoice(hint, targetBcp47, langPrefix, isPreview);
            lastAccent = accent;
            lastHint = hint;
            lastTargetBcp47 = targetBcp47;
            lastExactPreview = isPreview;
        }

        try {
            try {
                auto opts = synth.Options();
                opts.SpeakingRate(std::clamp(sysSpeed, 0.5, 2.0));
                opts.AudioPitch(std::clamp(sysPitch, 0.5, 2.0));
            } catch (...) {}
            std::wstring wtext = utf8ToWide(text);
            auto synthOp = synth.SynthesizeTextToStreamAsync(wtext);
            SpeechSynthesisStream stream{ nullptr };
            {
                ScopedCancelWatch cancelWatch(cancelSnap.get(), [synthOp]() {
                    try { synthOp.Cancel(); } catch (...) {}
                });
                stream = synthOp.get();
            }
            if (isSuperseded()) {
                stream.Close();
                emitPlaybackState(false, false);
                continue;
            }
            uint64_t sz = stream.Size();
            if (sz > 44 && sz < 16 * 1024 * 1024) {
                DataReader reader(stream.GetInputStreamAt(0));
                auto loadOp = reader.LoadAsync(static_cast<uint32_t>(sz));
                {
                    ScopedCancelWatch cancelWatch(cancelSnap.get(), [loadOp]() {
                        try { loadOp.Cancel(); } catch (...) {}
                    });
                    loadOp.get();
                }
                std::vector<uint8_t> wav(static_cast<size_t>(sz));
                reader.ReadBytes(wav);
                reader.Close();
                stream.Close();

                if (isSuperseded()) {
                    emitPlaybackState(false, false);
                    continue;
                }

                uint32_t wavSr = 24000;
                size_t wavOff = 0, wavSz = 0;
                if (parseWavPcm16Mono(wav, wavSr, wavOff, wavSz)) {
                    WaveOutPcmStreamer streamer;
                    if (streamer.pushChunk(wav.data() + wavOff, wavSz, wavSr, cancelSnap.get())) {
                        emitPlaybackState(true, false);
                        streamer.drainOrAbort(isSuperseded, cancelSnap.get());
                        emitPlaybackState(false, false);
                    } else if (isSuperseded()) {
                        emitPlaybackState(false, false);
                    } else {
                        const std::string err = streamer.errorMessage();
                        logWarn("System TTS playback error: " + err);
                        emitPlaybackState(false, false, isPreview ? err : "");
                    }
                } else {
                    int durationMs = computeWavDurationMs(wav);
                    emitPlaybackState(true, false);
                    if (PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr,
                                   SND_MEMORY | SND_ASYNC | SND_NODEFAULT)) {
                        {
                            std::unique_lock<std::mutex> lock(mu_);
                            cv_.wait_for(lock, std::chrono::milliseconds(durationMs),
                                         [&]() { return !running_ || pendingGen_ != curGen; });
                        }
                        PlaySoundW(nullptr, nullptr, 0);
                    }
                    emitPlaybackState(false, false);
                }
            } else {
                stream.Close();
                emitPlaybackState(false, false, isPreview ? "System voice returned empty audio" : "");
            }
        } catch (const hresult_canceled&) {
            PlaySoundW(nullptr, nullptr, 0);
            emitPlaybackState(false, false);
        } catch (const hresult_error& e) {
            if (isSuperseded()) {
                PlaySoundW(nullptr, nullptr, 0);
                emitPlaybackState(false, false);
                continue;
            }
            const std::string err = wideToUtf8(std::wstring(e.message().c_str()));
            logWarn("TTS synthesis error: " + err);
            PlaySoundW(nullptr, nullptr, 0);
            emitPlaybackState(false, false, isPreview ? err : "");
        } catch (...) {
            logWarn("TTS synthesis unknown error");
            PlaySoundW(nullptr, nullptr, 0);
            emitPlaybackState(false, false, isPreview ? "System voice synthesis failed" : "");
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
