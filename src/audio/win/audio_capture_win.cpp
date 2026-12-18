#include "audio/audio_capture.h"
#include "common/log.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

constexpr size_t kHeartbeatSamples20Ms = (kCaptionSampleRate * 20) / 1000; // 320 samples @ 16 kHz

bool isWaveFormatFloat(const WAVEFORMATEX* wfx) {
    if (!wfx) return false;
    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32) return true;
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && wfx->wBitsPerSample == 32;
    }
    return false;
}

bool isWaveFormatInt16(const WAVEFORMATEX* wfx) {
    if (!wfx) return false;
    if (wfx->wFormatTag == WAVE_FORMAT_PCM && wfx->wBitsPerSample == 16) return true;
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) && wfx->wBitsPerSample == 16;
    }
    return false;
}

class DeviceChangeNotifier final : public IMMNotificationClient {
public:
    explicit DeviceChangeNotifier(std::atomic<uint64_t>* gen, HANDLE wakeEvent)
        : gen_(gen), wakeEvent_(wakeEvent) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&refs_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IMMNotificationClient))) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { bump(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { bump(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole role, LPCWSTR) override {
        if (role == eConsole || role == eMultimedia) bump();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    void bump() {
        if (gen_) gen_->fetch_add(1, std::memory_order_acq_rel);
        if (wakeEvent_) SetEvent(wakeEvent_);
    }

    volatile LONG refs_ = 1;
    std::atomic<uint64_t>* gen_ = nullptr;
    HANDLE wakeEvent_ = nullptr;
};

struct WasapiEndpointStream {
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    uint32_t sampleRate = kCaptionSampleRate;
    uint32_t channels = 1;
    uint32_t blockAlign = 2;
    bool isFloat = false;
    bool isDirect16kMono = false;
    bool active = false;
    StreamingResampler16k resampler;

    void close() {
        if (client && active) client->Stop();
        capture.Reset();
        client.Reset();
        device.Reset();
        resampler.reset();
        active = false;
    }

    bool open(IMMDeviceEnumerator* enumr, bool isLoopback, std::string& outErr) {
        close();
        if (!enumr) { outErr = "Audio enumerator unavailable"; return false; }

        const EDataFlow flow = isLoopback ? eRender : eCapture;
        HRESULT hr = enumr->GetDefaultAudioEndpoint(flow, eConsole, &device);
        if (FAILED(hr) || !device) {
            hr = enumr->GetDefaultAudioEndpoint(flow, eMultimedia, &device);
        }
        if (FAILED(hr) || !device) {
            outErr = isLoopback ? "No active audio output device found" : "No active microphone found";
            return false;
        }

        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(hr) || !client) {
            outErr = "Failed to activate WASAPI audio client";
            return false;
        }

        const DWORD baseFlags = isLoopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        const REFERENCE_TIME bufDur = 2000000; // 200 ms buffer (prevents ring-buffer underruns)

        // Always open the endpoint's native mix format first (OBS/Chromium best practice: avoids Windows
        // APO / AUTOCONVERTPCM loopback channel-dropping & pitch/rate bugs on 48kHz/5.1/7.1 endpoints).
        WAVEFORMATEX* mixFmt = nullptr;
        HRESULT mixHr = client->GetMixFormat(&mixFmt);
        bool initializedNative = false;
        if (SUCCEEDED(mixHr) && mixFmt) {
            const bool flt = isWaveFormatFloat(mixFmt);
            const bool i16 = isWaveFormatInt16(mixFmt);
            if (flt || i16) {
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, baseFlags, bufDur, 0, mixFmt, nullptr);
                if (SUCCEEDED(hr)) {
                    sampleRate = mixFmt->nSamplesPerSec;
                    channels = mixFmt->nChannels;
                    blockAlign = mixFmt->nBlockAlign;
                    isFloat = flt;
                    isDirect16kMono = (i16 && sampleRate == kCaptionSampleRate && channels == 1);
                    initializedNative = true;
                }
            }
            CoTaskMemFree(mixFmt);
        }

        if (!initializedNative) {
            // Fallback for exotic integer-24-only capture drivers: request Windows SRC conversion
            client.Reset();
            if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(client.GetAddressOf()))) || !client) {
                outErr = "Failed to re-activate WASAPI audio client";
                return false;
            }
            WAVEFORMATEX want{};
            want.wFormatTag = WAVE_FORMAT_PCM;
            want.nChannels = 1;
            want.nSamplesPerSec = kCaptionSampleRate;
            want.wBitsPerSample = 16;
            want.nBlockAlign = 2;
            want.nAvgBytesPerSec = kCaptionSampleRate * 2u;
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                    baseFlags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                    bufDur, 0, &want, nullptr);
            if (FAILED(hr)) {
                outErr = "Audio device format unsupported by WASAPI shared mode";
                return false;
            }
            sampleRate = kCaptionSampleRate;
            channels = 1;
            blockAlign = 2;
            isFloat = false;
            isDirect16kMono = true;
        }

        if (FAILED(client->GetService(__uuidof(IAudioCaptureClient),
                                      reinterpret_cast<void**>(capture.GetAddressOf()))) || !capture) {
            outErr = "Failed to acquire WASAPI capture service";
            return false;
        }
        if (FAILED(client->Start())) {
            outErr = "Failed to start WASAPI audio stream";
            return false;
        }
        active = true;
        return true;
    }

    // Drains all queued packets into 16 kHz mono PCM samples. Returns false only on fatal device invalidation.
    bool drainTo16kMono(std::vector<int16_t>& outSamples) {
        outSamples.clear();
        if (!active || !capture) return true;

        UINT32 pktFrames = 0;
        while (SUCCEEDED(capture->GetNextPacketSize(&pktFrames)) && pktFrames > 0) {
            BYTE* data = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            HRESULT hr = capture->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
            if (FAILED(hr)) {
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) return false;
                break;
            }

            if (numFrames > 0) {
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data) {
                    const size_t outN = (sampleRate == kCaptionSampleRate)
                        ? numFrames
                        : std::max<size_t>(1, (static_cast<size_t>(numFrames) * kCaptionSampleRate) / std::max<uint32_t>(1u, sampleRate));
                    outSamples.insert(outSamples.end(), outN, 0);
                    resampler.reset();
                } else if (isDirect16kMono) {
                    const auto* s = reinterpret_cast<const int16_t*>(data);
                    outSamples.insert(outSamples.end(), s, s + numFrames);
                } else if (isFloat) {
                    resampler.processFloat(reinterpret_cast<const float*>(data),
                                           numFrames, channels, sampleRate, outSamples);
                } else {
                    resampler.processInt16(reinterpret_cast<const int16_t*>(data),
                                           numFrames, channels, sampleRate, outSamples);
                }
            }
            capture->ReleaseBuffer(numFrames);
        }
        return true;
    }
};

} // namespace

struct AudioCaptureEngine::Impl {
    std::atomic<bool> running{ false };
    std::atomic<bool> paused{ false };
    std::atomic<uint8_t> desiredSource{ static_cast<uint8_t>(AudioCaptureSource::System) };
    std::atomic<uint64_t> rebindGen{ 1 };
    std::atomic<float> meterLevel{ 0.0f };

    HANDLE wakeEvent = nullptr;
    std::thread worker;
    std::mutex cbMu;
    SamplesCallback onSamples;
    ErrorCallback onError;

    Impl() {
        wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    ~Impl() {
        stop();
        if (wakeEvent) {
            CloseHandle(wakeEvent);
            wakeEvent = nullptr;
        }
    }

    void stop() {
        const bool wasRunning = running.exchange(false, std::memory_order_acq_rel);
        if (wakeEvent) SetEvent(wakeEvent);
        if (worker.joinable()) worker.join();
        meterLevel.store(0.0f, std::memory_order_release);
        (void)wasRunning;
    }

    void emitError(const std::string& msg) {
        ErrorCallback cb;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            cb = onError;
        }
        if (cb) cb(msg);
    }

    void emitSamples(const int16_t* pcm, size_t count) {
        if (!pcm || count == 0) return;
        const float rawLvl = computePcm16MeterLevel(pcm, count);
        const float prev = meterLevel.load(std::memory_order_relaxed);
        const float smoothed = (rawLvl >= prev) ? (prev * 0.35f + rawLvl * 0.65f)
                                                : (prev * 0.78f + rawLvl * 0.22f);
        meterLevel.store(smoothed, std::memory_order_release);

        SamplesCallback cb;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            cb = onSamples;
        }
        if (cb) cb(pcm, count, smoothed);
    }

    void workerMain() {
        const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool shouldUninit = SUCCEEDED(coHr);

        ComPtr<IMMDeviceEnumerator> enumr;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      IID_PPV_ARGS(&enumr));
        if (FAILED(hr) || !enumr) {
            logErr("AudioCapture: MMDeviceEnumerator creation failed");
            emitError("Windows Audio service unavailable");
            running.store(false, std::memory_order_release);
            if (shouldUninit) CoUninitialize();
            return;
        }

        DeviceChangeNotifier* notifier = new DeviceChangeNotifier(&rebindGen, wakeEvent);
        enumr->RegisterEndpointNotificationCallback(notifier);

        WasapiEndpointStream sysStream;
        WasapiEndpointStream micStream;
        uint64_t appliedGen = 0;
        uint8_t appliedSrc = 255;
        uint64_t lastSampleTick = GetTickCount64();
        uint64_t nextRetryTick = 0;

        std::vector<int16_t> sysBuf, micBuf, mixBuf;
        const std::vector<int16_t> silence20Ms(kHeartbeatSamples20Ms, 0);

        while (running.load(std::memory_order_acquire)) {
            if (paused.load(std::memory_order_acquire)) {
                if (sysStream.active || micStream.active) {
                    sysStream.close();
                    micStream.close();
                    appliedGen = 0;
                }
                meterLevel.store(0.0f, std::memory_order_release);
                WaitForSingleObject(wakeEvent, 60);
                continue;
            }

            const uint64_t curGen = rebindGen.load(std::memory_order_acquire);
            const uint8_t wantSrc = desiredSource.load(std::memory_order_acquire);
            const uint64_t nowTick = GetTickCount64();

            if (curGen != appliedGen || wantSrc != appliedSrc) {
                if (nowTick >= nextRetryTick) {
                    sysStream.close();
                    micStream.close();

                    const auto srcEnum = static_cast<AudioCaptureSource>(wantSrc);
                    const bool needSys = (srcEnum == AudioCaptureSource::System || srcEnum == AudioCaptureSource::Both);
                    const bool needMic = (srcEnum == AudioCaptureSource::Microphone || srcEnum == AudioCaptureSource::Both);

                    std::string errSys, errMic;
                    bool okSys = !needSys || sysStream.open(enumr.Get(), /*isLoopback=*/true, errSys);
                    bool okMic = !needMic || micStream.open(enumr.Get(), /*isLoopback=*/false, errMic);

                    if ((needSys && okSys) || (needMic && okMic)) {
                        appliedGen = curGen;
                        appliedSrc = wantSrc;
                        nextRetryTick = 0;
                        lastSampleTick = nowTick;
                        logInfo(std::string("AudioCapture active: source=") + audioCaptureSourceToString(srcEnum) +
                                " sys=" + std::to_string(sysStream.sampleRate) + "Hz/" + std::to_string(sysStream.channels) + "ch" +
                                (needMic ? (" mic=" + std::to_string(micStream.sampleRate) + "Hz/" + std::to_string(micStream.channels) + "ch") : ""));
                    } else {
                        nextRetryTick = nowTick + 1200ULL;
                        emitError(!errSys.empty() ? errSys : errMic);
                    }
                }
            }

            bool ok1 = sysStream.drainTo16kMono(sysBuf);
            bool ok2 = micStream.drainTo16kMono(micBuf);
            if (!ok1 || !ok2) {
                // Device unplugged/invalidated mid-stream -> force immediate rebind on next tick
                appliedGen = 0;
                nextRetryTick = 0;
                continue;
            }

            if (!sysBuf.empty() && !micBuf.empty()) {
                mixPcm16MonoStreams(sysBuf.data(), sysBuf.size(), micBuf.data(), micBuf.size(), mixBuf);
                emitSamples(mixBuf.data(), mixBuf.size());
                lastSampleTick = GetTickCount64();
            } else if (!sysBuf.empty()) {
                emitSamples(sysBuf.data(), sysBuf.size());
                lastSampleTick = GetTickCount64();
            } else if (!micBuf.empty()) {
                emitSamples(micBuf.data(), micBuf.size());
                lastSampleTick = GetTickCount64();
            } else if ((sysStream.active || micStream.active) && (GetTickCount64() - lastSampleTick >= 32ULL)) {
                // WASAPI Loopback stops delivering packets when system audio output is paused/idle.
                // Injecting 20ms zero-PCM heartbeat lets VAD immediately detect trailing silence & flush captions!
                emitSamples(silence20Ms.data(), silence20Ms.size());
                lastSampleTick = GetTickCount64();
            }

            WaitForSingleObject(wakeEvent, 16);
        }

        sysStream.close();
        micStream.close();
        enumr->UnregisterEndpointNotificationCallback(notifier);
        notifier->Release();
        if (shouldUninit) CoUninitialize();
    }
};

AudioCaptureEngine::AudioCaptureEngine() : impl_(std::make_unique<Impl>()) {}
AudioCaptureEngine::~AudioCaptureEngine() { stop(); }

bool AudioCaptureEngine::start(AudioCaptureSource source, SamplesCallback onSamples, ErrorCallback onError) {
    stop();
    {
        std::lock_guard<std::mutex> lk(impl_->cbMu);
        impl_->onSamples = std::move(onSamples);
        impl_->onError = std::move(onError);
    }
    impl_->desiredSource.store(static_cast<uint8_t>(source), std::memory_order_release);
    impl_->paused.store(false, std::memory_order_release);
    impl_->rebindGen.fetch_add(1, std::memory_order_acq_rel);
    impl_->running.store(true, std::memory_order_release);
    if (impl_->wakeEvent) ResetEvent(impl_->wakeEvent);
    impl_->worker = std::thread([this]() { impl_->workerMain(); });
    return true;
}

void AudioCaptureEngine::stop() {
    if (impl_) impl_->stop();
}

void AudioCaptureEngine::switchSource(AudioCaptureSource source) {
    if (!impl_) return;
    const uint8_t prev = impl_->desiredSource.exchange(static_cast<uint8_t>(source), std::memory_order_acq_rel);
    if (prev != static_cast<uint8_t>(source)) {
        impl_->rebindGen.fetch_add(1, std::memory_order_acq_rel);
        if (impl_->wakeEvent) SetEvent(impl_->wakeEvent);
    }
}

void AudioCaptureEngine::setPaused(bool paused) {
    if (!impl_) return;
    const bool prev = impl_->paused.exchange(paused, std::memory_order_acq_rel);
    if (prev != paused) {
        if (!paused) impl_->rebindGen.fetch_add(1, std::memory_order_acq_rel);
        if (impl_->wakeEvent) SetEvent(impl_->wakeEvent);
    }
}

bool AudioCaptureEngine::isRunning() const {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

bool AudioCaptureEngine::isPaused() const {
    return impl_ && impl_->paused.load(std::memory_order_acquire);
}

AudioCaptureSource AudioCaptureEngine::activeSource() const {
    return impl_ ? static_cast<AudioCaptureSource>(impl_->desiredSource.load(std::memory_order_acquire))
                 : AudioCaptureSource::System;
}

float AudioCaptureEngine::currentMeterLevel() const {
    return impl_ ? impl_->meterLevel.load(std::memory_order_acquire) : 0.0f;
}

} // namespace hoverdict
