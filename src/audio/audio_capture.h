#pragma once

#include "audio/audio_codec.h"
#include "common/utf8.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace hoverdict {

enum class AudioCaptureSource : uint8_t {
    System = 0,
    Microphone = 1,
    Both = 2
};

inline AudioCaptureSource parseAudioCaptureSource(const std::string& raw) {
    const std::string s = toLowerAscii(trimAscii(raw));
    if (s == "mic" || s == "microphone") return AudioCaptureSource::Microphone;
    if (s == "both" || s == "all" || s == "meeting") return AudioCaptureSource::Both;
    return AudioCaptureSource::System;
}

inline const char* audioCaptureSourceToString(AudioCaptureSource src) {
    switch (src) {
        case AudioCaptureSource::Microphone: return "mic";
        case AudioCaptureSource::Both:       return "both";
        case AudioCaptureSource::System:
        default:                             return "system";
    }
}

// Non-blocking cross-platform 16 kHz mono PCM audio capture engine:
// - Windows: WASAPI Loopback (system render) + WASAPI Endpoint Capture (microphone) with
//   automatic default-device hot-swap and idle silence heartbeat.
// - macOS: ScreenCaptureKit audio-only SCStream (excluding HoverDict's own PID) + AVAudioEngine mic tap.
class AudioCaptureEngine {
public:
    using SamplesCallback = std::function<void(const int16_t* pcm16Mono, size_t sampleCount, float meterLevel)>;
    using ErrorCallback = std::function<void(const std::string& errorUtf8)>;

    AudioCaptureEngine();
    ~AudioCaptureEngine();

    AudioCaptureEngine(const AudioCaptureEngine&) = delete;
    AudioCaptureEngine& operator=(const AudioCaptureEngine&) = delete;

    bool start(AudioCaptureSource source, SamplesCallback onSamples, ErrorCallback onError = nullptr);
    void stop();

    void switchSource(AudioCaptureSource source);
    void setPaused(bool paused);

    bool isRunning() const;
    bool isPaused() const;
    AudioCaptureSource activeSource() const;
    float currentMeterLevel() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
