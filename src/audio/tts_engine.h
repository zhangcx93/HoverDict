#pragma once

#include "audio/tts_cloud.h"
#include "audio/tts_lang.h"
#include "audio/tts_local.h"
#include "common/types.h"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace hoverdict {

// Async cross-platform TTS engine (WinRT SpeechSynthesizer / WinMM streaming Cloud TTS on Windows;
// AVSpeechSynthesizer / AVAudioPlayer Cloud TTS on macOS). Non-blocking on caller/UI threads.
class TtsEngine {
public:
    using StateCallback = std::function<void(uint64_t gen, bool speaking)>;

    TtsEngine();
    ~TtsEngine();

    void start(StateCallback onStateChanged);
    void stop();

    void updateConfig(const std::string& accent, const std::string& voiceHint);
    void updateCloudConfig(const TtsCloudConfig& cloudCfg);
    void updateLocalConfig(const TtsLocalConfig& localCfg);
    void checkLocalIdleUnload(uint64_t nowMs,
                              uint64_t idleTimeoutMs = LocalTtsRuntime::kDefaultIdleUnloadMs);
    void unloadLocalRuntimeAsync();
    void unloadLocalRuntimeBlocking();
    bool isLocalRuntimeRunning() const;
    // Queues `text` (with optional contextual/LLM `langHint`, e.g. "ja", "ko", "fr", "de", "zh-CN")
    // for async synthesis/playback and returns its monotonic generation ID (0 if empty or not running).
    uint64_t speakAsync(const std::string& text, const std::string& langHint = {});
    void cancelPlayback();

private:
    void workerLoop();

    StateCallback onState_;
    std::mutex mu_;
    uint64_t pendingGen_ = 0;
    std::string accent_ = "us";
    std::string voiceHint_;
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
    bool unloadLocalRequested_ = false;
    uint64_t idleUnloadCheckNowMs_ = 0;
    uint64_t idleUnloadTimeoutMs_ = LocalTtsRuntime::kDefaultIdleUnloadMs;
    std::shared_ptr<std::atomic<bool>> activeCancel_;
    std::thread worker_;
#endif
};

} // namespace hoverdict
