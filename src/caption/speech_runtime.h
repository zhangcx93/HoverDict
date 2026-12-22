#pragma once

#include "ai/model_manager.h"
#include "common/types.h"
#include "platform/process.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>

namespace hoverdict {

// Returns true if `modelNameOrId` is a multimodal omni model capable of direct audio input
// via `/v1/chat/completions` `input_audio` (e.g. Gemma 4 E2B/E4B/12B, Voxtral, Qwen2.5/3-Omni, Ultravox).
bool isAudioCapableOmniModelName(const std::string& modelNameOrId);

// Lazy on-demand local speech `llama-server` runner (e.g. Qwen3-ASR 0.6B / 1.7B on port 18082).
// Occupies 0 MB RAM/VRAM when Live Caption is closed; starts asynchronously on demand when Live Caption
// opens and terminates immediately when Live Caption stops.
class SpeechRuntimeRunner {
public:
    static constexpr int kDefaultSpeechPort = 18082;
    using StatusFn = std::function<void(const std::string& statusText)>;

    SpeechRuntimeRunner() = default;
    ~SpeechRuntimeRunner();

    SpeechRuntimeRunner(const SpeechRuntimeRunner&) = delete;
    SpeechRuntimeRunner& operator=(const SpeechRuntimeRunner&) = delete;

    // Resolves the installed SpeechRecognition model for `cfg` (returns false if none installed).
    static bool resolveInstalledSpeechModel(const AppConfig& cfg,
                                            const ModelManager& modelMgr,
                                            InstalledModel& outModel);

    // Ensures the on-demand speech llama-server is running and healthy for `speechModel`.
    // Must be called from a background worker thread (never the UI thread).
    bool ensureReady(const AppConfig& cfg,
                     const InstalledModel& speechModel,
                     const std::atomic<bool>* cancelFlag,
                     const StatusFn& onStatus,
                     std::string& outEndpointUrl,
                     std::string& outModelAlias,
                     std::string& outError);

    // Signals any in-flight startup to abort cooperatively without blocking.
    void requestAbort();

    // Terminates the managed speech llama-server process immediately, freeing 100% of VRAM/RAM.
    // Call from a background worker thread (or destructor on shutdown).
    void stopImmediate();

    bool isRunning() const { return running_.load(std::memory_order_acquire); }

private:
    mutable std::mutex mu_;
    platform::ManagedProcess proc_;
    std::string activeModelPath_;
    std::string activeMmprojPath_;
    std::string activeAlias_;
    int port_ = kDefaultSpeechPort;
    std::atomic<bool> running_{ false };
    std::atomic<uint64_t> abortEpoch_{ 0 };
};

} // namespace hoverdict
