#pragma once

#include "audio/tts_cloud.h"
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
    // Queues `text` for async synthesis/playback and returns its monotonic generation ID
    // (0 if `text` is empty or the engine is not running).
    uint64_t speakAsync(const std::string& text);
    void cancelPlayback();

private:
    void workerLoop();

    StateCallback onState_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::string pendingText_;
    uint64_t pendingGen_ = 0;
    std::string accent_ = "us";
    std::string voiceHint_;
    TtsCloudConfig cloudCfg_;
    std::shared_ptr<std::atomic<bool>> activeCancel_;
    bool running_ = false;
    std::thread worker_;
};

} // namespace hoverdict
