#pragma once

#include "common/types.h"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace hoverdict {

// Zero-bloat async TTS engine using built-in Windows WinRT SpeechSynthesizer.
// 100% non-blocking on caller/UI threads (all WinMM/WinRT calls stay strictly on worker thread).
class TtsEngine {
public:
    using StateCallback = std::function<void(uint64_t gen, bool speaking)>;

    TtsEngine();
    ~TtsEngine();

    void start(StateCallback onStateChanged);
    void stop();

    void updateConfig(const std::string& accent, const std::string& voiceHint);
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
    bool running_ = false;
    std::thread worker_;
};

} // namespace hoverdict
