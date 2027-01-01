#pragma once

#include "audio/tts_cloud.h"
#include "audio/tts_lang.h"
#include "audio/tts_local.h"
#include "audio/tts_voices.h"
#include "common/cancel_signal.h"
#include "common/types.h"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace hoverdict {

struct TtsPreviewRequest {
    enum class Engine { System = 0, Cloud = 1, Local = 2 };
    Engine engine = Engine::System;
    std::string text;
    std::string langHint;
    std::string accent = "us";
    std::string systemVoiceId;
    double systemSpeed = 1.0;
    double systemPitch = 1.0;
    TtsCloudConfig cloudCfg;
    TtsLocalConfig localCfg;
};

// Enumerates installed OS built-in voices (WinRT AllVoices on Windows; AVSpeechSynthesisVoice on macOS).
// Must be invoked from a background worker thread (never the UI thread).
std::vector<SystemTtsVoiceInfo> enumerateSystemTtsVoices();

// Async cross-platform TTS engine (WinRT SpeechSynthesizer / WinMM streaming Cloud TTS on Windows;
// AVSpeechSynthesizer / AVAudioPlayer Cloud TTS on macOS). Non-blocking on caller/UI threads.
class TtsEngine {
public:
    using StateCallback = std::function<void(uint64_t gen, bool speaking)>;
    using PreviewCallback = std::function<void(uint64_t gen, bool playing, bool loading, const std::string& error)>;

    TtsEngine();
    ~TtsEngine();

    void start(StateCallback onStateChanged);
    void stop();

    void updateConfig(const std::string& accent, const std::string& voiceHint,
                      double speed = 1.0, double pitch = 1.0);
    void updateCloudConfig(const TtsCloudConfig& cloudCfg);
    void updateLocalConfig(const TtsLocalConfig& localCfg);
    void checkLocalIdleUnload(uint64_t nowMs,
                              uint64_t idleTimeoutMs = LocalTtsRuntime::kDefaultIdleUnloadMs);
    void unloadLocalRuntimeAsync();
    void unloadLocalRuntimeBlocking();
    bool isLocalRuntimeRunning() const;
    uint64_t nextLocalIdleUnloadDeadlineMs(uint64_t nowMs = 0,
                                           uint64_t idleTimeoutMs = LocalTtsRuntime::kDefaultIdleUnloadMs) const {
        return localRuntime_ ? localRuntime_->nextIdleUnloadDeadlineMs(nowMs, idleTimeoutMs) : 0;
    }
    // Queues `text` (with optional contextual/LLM `langHint`, e.g. "ja", "ko", "fr", "de", "zh-CN")
    // for async synthesis/playback and returns its monotonic generation ID (0 if empty or not running).
    uint64_t speakAsync(const std::string& text, const std::string& langHint = {});
    // Plays a one-shot trial demo using the explicit engine/voice in `req` without mutating saved
    // TtsEngine settings and without silently falling back to OS TTS if Cloud/Local fails.
    uint64_t previewAsync(const TtsPreviewRequest& req, PreviewCallback onPreviewState);
    void cancelPlayback();

private:
    void workerLoop();

    StateCallback onState_;
    std::mutex mu_;
    uint64_t pendingGen_ = 0;
    std::string accent_ = "us";
    std::string voiceHint_;
    double systemSpeed_ = 1.0;
    double systemPitch_ = 1.0;
    TtsCloudConfig cloudCfg_;
    TtsLocalConfig localCfg_;
    std::shared_ptr<LocalTtsRuntime> localRuntime_;
    bool running_ = false;
#ifndef __APPLE__
    std::condition_variable cv_;
    uint64_t processedGen_ = 0;
    bool workerActive_ = false;
    std::string pendingText_;
    std::string pendingLangHint_;
    bool pendingIsPreview_ = false;
    TtsPreviewRequest pendingPreviewReq_;
    PreviewCallback pendingPreviewCb_;
    bool unloadLocalRequested_ = false;
    uint64_t idleUnloadCheckNowMs_ = 0;
    uint64_t idleUnloadTimeoutMs_ = LocalTtsRuntime::kDefaultIdleUnloadMs;
    LatestCancelSlot activeCancel_;
    std::thread worker_;
#endif
};

} // namespace hoverdict
