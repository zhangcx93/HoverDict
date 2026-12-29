#include "audio/audio_capture.h"
#include "audio/win/audio_meter_wake_win.h"
#include "common/log.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <wrl/client.h>

#if __has_include(<audioclientactivationparams.h>)
#include <audioclientactivationparams.h>
#else
#ifndef VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK
#define VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK L"VAD\\Process_Loopback"
typedef enum PROCESS_LOOPBACK_MODE {
    PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE = 0,
    PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE = 1
} PROCESS_LOOPBACK_MODE;
typedef struct AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS {
    DWORD TargetProcessId;
    PROCESS_LOOPBACK_MODE ProcessLoopbackMode;
} AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS;
typedef enum AUDIOCLIENT_ACTIVATION_TYPE {
    AUDIOCLIENT_ACTIVATION_TYPE_DEFAULT = 0,
    AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1
} AUDIOCLIENT_ACTIVATION_TYPE;
typedef struct AUDIOCLIENT_ACTIVATION_PARAMS {
    AUDIOCLIENT_ACTIVATION_TYPE ActivationType;
    union { AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS ProcessLoopbackParams; };
} AUDIOCLIENT_ACTIVATION_PARAMS;
#endif
#endif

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

constexpr size_t kMaxSilenceChunkSamples = (kCaptionSampleRate * 80) / 1000; // 1280 samples (80 ms)
constexpr uint64_t kSilenceTailFlushHorizonMs = 4000ULL;

bool hasAudiblePcm16Samples(const std::vector<int16_t>& buf) {
    for (int16_t s : buf) {
        if (s <= -12 || s >= 12) return true;
    }
    return false;
}

struct ScopedMmcssAudioThread {
    HMODULE mod = nullptr;
    HANDLE task = nullptr;
    using SetFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    using RevertFn = BOOL(WINAPI*)(HANDLE);
    RevertFn revertFn = nullptr;

    ScopedMmcssAudioThread() {
        mod = LoadLibraryW(L"avrt.dll");
        if (!mod) return;
        auto setFn = reinterpret_cast<SetFn>(GetProcAddress(mod, "AvSetMmThreadCharacteristicsW"));
        revertFn = reinterpret_cast<RevertFn>(GetProcAddress(mod, "AvRevertMmThreadCharacteristics"));
        if (setFn && revertFn) {
            DWORD taskIdx = 0;
            task = setFn(L"Audio", &taskIdx);
        }
    }
    ~ScopedMmcssAudioThread() {
        if (task && revertFn) revertFn(task);
        if (mod) FreeLibrary(mod);
    }
};

std::wstring queryDefaultEndpointId(IMMDeviceEnumerator* enumr, bool isLoopback) {
    if (!enumr) return {};
    const EDataFlow flow = isLoopback ? eRender : eCapture;
    ComPtr<IMMDevice> dev;
    HRESULT hr = enumr->GetDefaultAudioEndpoint(flow, eConsole, &dev);
    if (FAILED(hr) || !dev) {
        hr = enumr->GetDefaultAudioEndpoint(flow, eMultimedia, &dev);
    }
    if (FAILED(hr) || !dev) return {};
    LPWSTR rawId = nullptr;
    std::wstring out;
    if (SUCCEEDED(dev->GetId(&rawId)) && rawId) {
        out = rawId;
        CoTaskMemFree(rawId);
    }
    return out;
}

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
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { bump(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { bump(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole role, LPCWSTR) override {
        if (role == eConsole || role == eMultimedia || role == eCommunications) bump();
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

class ProcessLoopbackActivationHandler final
    : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    ProcessLoopbackActivationHandler() { doneEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~ProcessLoopbackActivationHandler() { if (doneEvent_) CloseHandle(doneEvent_); }

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = InterlockedDecrement(&refs_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, __uuidof(IUnknown)) ||
            IsEqualIID(riid, __uuidof(IActivateAudioInterfaceCompletionHandler))) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, __uuidof(IAgileObject))) {
            *ppv = static_cast<IAgileObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
        HRESULT hrAct = E_FAIL;
        ComPtr<IUnknown> unk;
        if (op && SUCCEEDED(op->GetActivateResult(&hrAct, &unk)) && SUCCEEDED(hrAct) && unk) {
            result_ = unk.As(&client_);
        } else {
            result_ = hrAct;
        }
        if (doneEvent_) SetEvent(doneEvent_);
        return S_OK;
    }

    bool wait(DWORD timeoutMs, ComPtr<IAudioClient>& outClient) const {
        if (!doneEvent_ || WaitForSingleObject(doneEvent_, timeoutMs) != WAIT_OBJECT_0) return false;
        if (FAILED(result_) || !client_) return false;
        outClient = client_;
        return true;
    }

private:
    volatile LONG refs_ = 1;
    HANDLE doneEvent_ = nullptr;
    HRESULT result_ = E_FAIL;
    ComPtr<IAudioClient> client_;
};

struct WasapiEndpointStream {
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    HANDLE event = nullptr;
    uint32_t sampleRate = kCaptionSampleRate;
    uint32_t channels = 1;
    uint32_t blockAlign = 2;
    bool isFloat = false;
    bool isDirect16kMono = false;
    bool isProcessLoopback = false;
    bool eventDriven = false;
    bool active = false;
    std::wstring deviceId;
    StreamingResampler16k resampler;

    ~WasapiEndpointStream() {
        close();
        if (event) {
            CloseHandle(event);
            event = nullptr;
        }
    }

    HANDLE ensureEvent() {
        if (!event) event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        else ResetEvent(event);
        return event;
    }

    void close() {
        if (client && active) client->Stop();
        capture.Reset();
        client.Reset();
        device.Reset();
        deviceId.clear();
        resampler.reset();
        if (event) ResetEvent(event);
        isProcessLoopback = false;
        eventDriven = false;
        active = false;
    }

    static bool activateProcessLoopbackClient(ComPtr<IAudioClient>& outClient) {
        AUDIOCLIENT_ACTIVATION_PARAMS ap{};
        ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        ap.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
        ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;

        PROPVARIANT actPv{};
        actPv.vt = VT_BLOB;
        actPv.blob.cbSize = sizeof(ap);
        actPv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);

        ComPtr<ProcessLoopbackActivationHandler> handler;
        handler.Attach(new ProcessLoopbackActivationHandler());
        ComPtr<IActivateAudioInterfaceAsyncOperation> op;
        const HRESULT hr = ActivateAudioInterfaceAsync(
            VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &actPv, handler.Get(), &op);
        if (FAILED(hr)) return false;
        return handler->wait(2000, outClient) && static_cast<bool>(outClient);
    }

    // Windows 10 Build 20348+ / Windows 11 pre-master-volume Process Loopback:
    // taps all other applications' raw audio BEFORE Windows master volume, endpoint mute, and OEM APOs
    // (critical on HDMI/DP monitors & USB DACs without hardware volume where software master volume
    // otherwise attenuates standard endpoint loopback by -20..-40 dB), while automatically excluding
    // HoverDict's own process tree (zero TTS feedback loop).
    bool openProcessLoopback(IMMDeviceEnumerator* enumr) {
        const std::wstring defId = queryDefaultEndpointId(enumr, /*isLoopback=*/true);
        if (defId.empty()) return false;

        ComPtr<IAudioClient> plClient;
        if (!activateProcessLoopbackClient(plClient)) return false;

        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        wf.nChannels = 2;
        wf.nSamplesPerSec = 48000;
        wf.wBitsPerSample = 32;
        wf.nBlockAlign = 8;
        wf.nAvgBytesPerSec = 48000u * 8u;
        const REFERENCE_TIME bufDur = 2000000; // 200 ms buffer

        bool useEventCb = false;
        HANDLE ev = ensureEvent();
        HRESULT hr = E_FAIL;
        if (ev) {
            hr = plClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                      AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                      bufDur, 0, &wf, nullptr);
            if (SUCCEEDED(hr) && SUCCEEDED(plClient->SetEventHandle(ev))) {
                useEventCb = true;
            } else {
                plClient.Reset();
                if (!activateProcessLoopbackClient(plClient)) return false;
            }
        }
        if (!useEventCb) {
            hr = plClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, bufDur, 0, &wf, nullptr);
            if (FAILED(hr)) return false;
        }

        ComPtr<IAudioCaptureClient> plCap;
        if (FAILED(plClient->GetService(__uuidof(IAudioCaptureClient),
                                        reinterpret_cast<void**>(plCap.GetAddressOf()))) || !plCap) {
            return false;
        }
        if (FAILED(plClient->Start())) return false;

        client = std::move(plClient);
        capture = std::move(plCap);
        deviceId = defId;
        sampleRate = 48000;
        channels = 2;
        blockAlign = 8;
        isFloat = true;
        isDirect16kMono = false;
        isProcessLoopback = true;
        eventDriven = useEventCb;
        active = true;
        return true;
    }

    bool open(IMMDeviceEnumerator* enumr, bool isLoopback, std::string& outErr) {
        close();
        if (!enumr) { outErr = "Audio enumerator unavailable"; return false; }

        if (isLoopback && openProcessLoopback(enumr)) {
            return true;
        }

        const EDataFlow flow = isLoopback ? eRender : eCapture;
        HRESULT hr = enumr->GetDefaultAudioEndpoint(flow, eConsole, &device);
        if (FAILED(hr) || !device) {
            hr = enumr->GetDefaultAudioEndpoint(flow, eMultimedia, &device);
        }
        if (FAILED(hr) || !device) {
            outErr = isLoopback ? "No active audio output device found" : "No active microphone found";
            return false;
        }
        LPWSTR rawId = nullptr;
        if (SUCCEEDED(device->GetId(&rawId)) && rawId) {
            deviceId = rawId;
            CoTaskMemFree(rawId);
        }

        auto activateEndpointClient = [&]() -> bool {
            client.Reset();
            return SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                              reinterpret_cast<void**>(client.GetAddressOf()))) &&
                   static_cast<bool>(client);
        };
        if (!activateEndpointClient()) {
            outErr = "Failed to activate WASAPI audio client";
            return false;
        }

        const DWORD baseFlags = isLoopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        const REFERENCE_TIME bufDur = 2000000; // 200 ms buffer (prevents ring-buffer underruns)
        HANDLE ev = ensureEvent();
        bool useEventCb = false;

        auto tryInitWithOptionalEvent = [&](DWORD flags, const WAVEFORMATEX* fmt) -> bool {
            if (ev) {
                if (!client && !activateEndpointClient()) return false;
                if (SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                                 flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                 bufDur, 0, fmt, nullptr)) &&
                    SUCCEEDED(client->SetEventHandle(ev))) {
                    useEventCb = true;
                    return true;
                }
                client.Reset();
            }
            if (!client && !activateEndpointClient()) return false;
            if (SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, bufDur, 0, fmt, nullptr))) {
                useEventCb = false;
                return true;
            }
            client.Reset();
            return false;
        };

        // Always open the endpoint's native mix format first (OBS/Chromium best practice: avoids Windows
        // APO / AUTOCONVERTPCM loopback channel-dropping & pitch/rate bugs on 48kHz/5.1/7.1 endpoints).
        WAVEFORMATEX* mixFmt = nullptr;
        HRESULT mixHr = client->GetMixFormat(&mixFmt);
        bool initializedNative = false;
        if (SUCCEEDED(mixHr) && mixFmt) {
            const bool flt = isWaveFormatFloat(mixFmt);
            const bool i16 = isWaveFormatInt16(mixFmt);
            if ((flt || i16) && tryInitWithOptionalEvent(baseFlags, mixFmt)) {
                sampleRate = mixFmt->nSamplesPerSec;
                channels = mixFmt->nChannels;
                blockAlign = mixFmt->nBlockAlign;
                isFloat = flt;
                isDirect16kMono = (i16 && sampleRate == kCaptionSampleRate && channels == 1);
                initializedNative = true;
            }
            CoTaskMemFree(mixFmt);
        }

        if (!initializedNative) {
            // Fallback for exotic integer-24-only capture drivers: request Windows SRC conversion
            WAVEFORMATEX want{};
            want.wFormatTag = WAVE_FORMAT_PCM;
            want.nChannels = 1;
            want.nSamplesPerSec = kCaptionSampleRate;
            want.wBitsPerSample = 16;
            want.nBlockAlign = 2;
            want.nAvgBytesPerSec = kCaptionSampleRate * 2u;
            if (!tryInitWithOptionalEvent(
                    baseFlags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                    &want)) {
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
        eventDriven = useEventCb;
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
                    resampler.processSilence(numFrames, sampleRate, outSamples);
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
        const float prev = meterLevel.load(std::memory_order_relaxed);
        const float smoothed = smoothPcm16MeterLevel(prev, pcm, count);
        meterLevel.store(smoothed, std::memory_order_seq_cst);
        notifyWin32CaptionMeterAudible(smoothed);

        SamplesCallback cb;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            cb = onSamples;
        }
        if (cb) cb(pcm, count, smoothed);
    }

    void workerMain() {
        ScopedMmcssAudioThread mmcssGuard;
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
        DualStreamAudioMixer16k mixer;
        IdleSilencePacer16k silencePacer;
        uint64_t appliedGen = 0;
        uint8_t appliedSrc = 255;
        uint64_t nextRetryTick = 0;
        uint64_t lastAudibleTick = 0;

        std::vector<int16_t> sysBuf, micBuf, mixBuf;
        const std::vector<int16_t> silenceBlock(kMaxSilenceChunkSamples, 0);

        while (running.load(std::memory_order_acquire)) {
            if (paused.load(std::memory_order_acquire)) {
                if (sysStream.active || micStream.active) {
                    sysStream.close();
                    micStream.close();
                    mixer.reset();
                    silencePacer.reset(0);
                    appliedGen = 0;
                }
                lastAudibleTick = 0;
                meterLevel.store(0.0f, std::memory_order_seq_cst);
                WaitForSingleObject(wakeEvent, INFINITE);
                continue;
            }

            const uint64_t curGen = rebindGen.load(std::memory_order_acquire);
            const uint8_t wantSrc = desiredSource.load(std::memory_order_acquire);
            const uint64_t nowTick = GetTickCount64();

            if (curGen != appliedGen || wantSrc != appliedSrc) {
                const auto srcEnum = static_cast<AudioCaptureSource>(wantSrc);
                const bool needSys = (srcEnum == AudioCaptureSource::System || srcEnum == AudioCaptureSource::Both);
                const bool needMic = (srcEnum == AudioCaptureSource::Microphone || srcEnum == AudioCaptureSource::Both);

                // Avoid tearing down healthy live streams when unrelated audio endpoints change state.
                const bool sysStillMatches = !needSys
                    ? !sysStream.active
                    : (sysStream.active && !sysStream.deviceId.empty() &&
                       sysStream.deviceId == queryDefaultEndpointId(enumr.Get(), true));
                const bool micStillMatches = !needMic
                    ? !micStream.active
                    : (micStream.active && !micStream.deviceId.empty() &&
                       micStream.deviceId == queryDefaultEndpointId(enumr.Get(), false));

                if (wantSrc == appliedSrc && sysStillMatches && micStillMatches) {
                    appliedGen = curGen;
                } else if (nowTick >= nextRetryTick) {
                    if (!needSys || !sysStillMatches) sysStream.close();
                    if (!needMic || !micStillMatches) micStream.close();
                    if (wantSrc != appliedSrc) mixer.reset();

                    std::string errSys, errMic;
                    bool okSys = !needSys || sysStream.active || sysStream.open(enumr.Get(), /*isLoopback=*/true, errSys);
                    bool okMic = !needMic || micStream.active || micStream.open(enumr.Get(), /*isLoopback=*/false, errMic);

                    if ((needSys && okSys) || (needMic && okMic)) {
                        // Only latch appliedGen if every requested endpoint succeeded; if one device in
                        // Both mode was missing, keep retrying cleanly on device plug-in / backoff.
                        if ((!needSys || okSys) && (!needMic || okMic)) {
                            appliedGen = curGen;
                            nextRetryTick = 0;
                        } else {
                            nextRetryTick = nowTick + 1500ULL;
                        }
                        appliedSrc = wantSrc;
                        silencePacer.reset(nowTick);
                        logInfo(std::string("AudioCapture active: source=") + audioCaptureSourceToString(srcEnum) +
                                " sys=" + std::to_string(sysStream.sampleRate) + "Hz/" + std::to_string(sysStream.channels) + "ch" +
                                (sysStream.active ? (sysStream.isProcessLoopback ? " [pre-volume]" : " [endpoint]") : "") +
                                (sysStream.active && sysStream.eventDriven ? " [event]" : "") +
                                (needMic ? (" mic=" + std::to_string(micStream.sampleRate) + "Hz/" + std::to_string(micStream.channels) + "ch" +
                                            (micStream.active && micStream.eventDriven ? " [event]" : "")) : ""));
                    } else {
                        nextRetryTick = nowTick + 1200ULL;
                        emitError(!errSys.empty() ? errSys : errMic);
                    }
                }
            }

            bool ok1 = sysStream.drainTo16kMono(sysBuf);
            bool ok2 = micStream.drainTo16kMono(micBuf);
            if (!ok1 || !ok2) {
                if (!ok1) sysStream.close();
                if (!ok2) micStream.close();
                appliedGen = 0;
                nextRetryTick = 0;
                continue;
            }

            const uint64_t postDrainTick = GetTickCount64();
            if (hasAudiblePcm16Samples(sysBuf) || hasAudiblePcm16Samples(micBuf)) {
                lastAudibleTick = postDrainTick;
            }
            const bool withinSilenceFlushTail =
                (lastAudibleTick != 0 && postDrainTick <= lastAudibleTick + kSilenceTailFlushHorizonMs);

            if (sysStream.active && micStream.active) {
                if (!sysBuf.empty()) mixer.pushSystem(sysBuf.data(), sysBuf.size(), postDrainTick);
                if (!micBuf.empty()) mixer.pushMic(micBuf.data(), micBuf.size(), postDrainTick);
                mixer.drainReady(postDrainTick, true, true, mixBuf);
                if (!mixBuf.empty()) {
                    emitSamples(mixBuf.data(), mixBuf.size());
                    silencePacer.onRealSamples(postDrainTick, mixBuf.size());
                } else if (withinSilenceFlushTail) {
                    if (size_t silN = silencePacer.pollSilenceSamples(postDrainTick); silN > 0) {
                        emitSamples(silenceBlock.data(), std::min(silN, silenceBlock.size()));
                    }
                } else {
                    silencePacer.reset(0);
                    meterLevel.store(0.0f, std::memory_order_seq_cst);
                }
            } else if (!sysBuf.empty()) {
                emitSamples(sysBuf.data(), sysBuf.size());
                silencePacer.onRealSamples(postDrainTick, sysBuf.size());
            } else if (!micBuf.empty()) {
                emitSamples(micBuf.data(), micBuf.size());
                silencePacer.onRealSamples(postDrainTick, micBuf.size());
            } else if (sysStream.active || micStream.active) {
                if (withinSilenceFlushTail) {
                    if (size_t silN = silencePacer.pollSilenceSamples(postDrainTick); silN > 0) {
                        // WASAPI Loopback stops delivering packets when system audio output is paused/idle.
                        // Pumping exact 1.0x wall-clock zero-PCM for 4.0s flushes VAD & Realtime turns cleanly,
                        // then drops to INFINITE (0.0 Hz) kernel event wait until the first new audio sample.
                        emitSamples(silenceBlock.data(), std::min(silN, silenceBlock.size()));
                    }
                } else {
                    silencePacer.reset(0);
                    meterLevel.store(0.0f, std::memory_order_seq_cst);
                }
            }

            if (rebindGen.load(std::memory_order_acquire) != appliedGen && nextRetryTick == 0) {
                continue;
            }

            HANDLE waitHandles[3] = { wakeEvent, nullptr, nullptr };
            DWORD handleCount = 1;
            if (sysStream.active && sysStream.eventDriven && sysStream.event) {
                waitHandles[handleCount++] = sysStream.event;
            }
            if (micStream.active && micStream.eventDriven && micStream.event) {
                waitHandles[handleCount++] = micStream.event;
            }

            const bool anyNonEventFallback =
                (sysStream.active && !sysStream.eventDriven) || (micStream.active && !micStream.eventDriven);
            const bool mixerPending =
                (sysStream.active && micStream.active) && (!mixer.sysFifo.empty() || !mixer.micFifo.empty());
            const uint64_t waitNowTick = GetTickCount64();
            DWORD waitMs = INFINITE;
            if (anyNonEventFallback) {
                waitMs = 16;
            } else if (mixerPending) {
                waitMs = 16;
            } else if (lastAudibleTick != 0 && waitNowTick <= lastAudibleTick + kSilenceTailFlushHorizonMs) {
                waitMs = 50;
            }
            if (nextRetryTick != 0) {
                const DWORD retryWait = (waitNowTick < nextRetryTick)
                    ? static_cast<DWORD>(std::min<uint64_t>(nextRetryTick - waitNowTick, 1500ULL))
                    : 0u;
                if (waitMs == INFINITE || retryWait < waitMs) waitMs = retryWait;
            }

            WaitForMultipleObjects(handleCount, waitHandles, FALSE, waitMs);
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
