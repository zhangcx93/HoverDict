#include "audio/tts_engine.h"
#include "common/cancel_signal.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

@interface HoverDictSpeechUtterance : AVSpeechUtterance
@property (nonatomic, assign) uint64_t generation;
@property (nonatomic, assign) BOOL isPreview;
@end

@implementation HoverDictSpeechUtterance
@end

namespace hoverdict {
namespace {

// Lightweight AudioToolbox streaming PCM16 mono player (runs strictly on MacTtsRuntime's
// serial streamQueue). Begins playback on the very first decoded PCM chunk and aborts in <10ms.
class AudioQueuePcmStreamer {
public:
    ~AudioQueuePcmStreamer() { close(true); }

    bool pushChunk(const uint8_t* data, size_t len, uint32_t sampleRate) {
        const size_t alignedLen = len & ~size_t(1);
        if (!data || alignedLen < 2) return true;
        if (!queue_ && !open(sampleRate)) return false;

        constexpr size_t kMaxBufBytes = 32768;
        size_t offset = 0;
        while (offset < alignedLen) {
            const size_t slice = std::min(kMaxBufBytes, alignedLen - offset);
            AudioQueueBufferRef buf = nullptr;
            if (AudioQueueAllocateBuffer(queue_, static_cast<UInt32>(slice), &buf) != noErr || !buf) {
                deviceFailed_ = true;
                return false;
            }
            std::memcpy(buf->mAudioData, data + offset, slice);
            buf->mAudioDataByteSize = static_cast<UInt32>(slice);

            {
                std::lock_guard<std::mutex> lk(mu_);
                ++inFlight_;
            }
            if (AudioQueueEnqueueBuffer(queue_, buf, 0, nullptr) != noErr) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (inFlight_ > 0) --inFlight_;
                }
                AudioQueueFreeBuffer(queue_, buf);
                deviceFailed_ = true;
                return false;
            }
            if (!started_) {
                if (AudioQueueStart(queue_, nullptr) != noErr) {
                    deviceFailed_ = true;
                    close(true);
                    return false;
                }
                started_ = true;
            }
            offset += slice;
        }
        return true;
    }

    void drainOrAbort(const std::function<bool()>& isCancelled) {
        if (!queue_) return;
        std::unique_lock<std::mutex> lk(mu_);
        while (inFlight_ > 0) {
            if (isCancelled && isCancelled()) {
                lk.unlock();
                close(true);
                return;
            }
            cv_.wait_for(lk, std::chrono::milliseconds(20));
        }
        lk.unlock();
        close(false);
    }

    void notifyCancel() {
        cv_.notify_all();
    }

    void abortImmediate() { close(true); }
    bool hasDeviceError() const { return deviceFailed_; }

private:
    static void outputCallback(void* userData, AudioQueueRef q, AudioQueueBufferRef buf) {
        auto* self = static_cast<AudioQueuePcmStreamer*>(userData);
        if (!self) return;
        if (!self->disposing_.load(std::memory_order_acquire)) {
            AudioQueueFreeBuffer(q, buf);
        }
        {
            std::lock_guard<std::mutex> lk(self->mu_);
            if (self->inFlight_ > 0) --self->inFlight_;
        }
        self->cv_.notify_all();
    }

    bool open(uint32_t sampleRate) {
        if (sampleRate < 8000u || sampleRate > 96000u) sampleRate = 24000u;
        AudioStreamBasicDescription fmt{};
        fmt.mSampleRate = static_cast<Float64>(sampleRate);
        fmt.mFormatID = kAudioFormatLinearPCM;
        fmt.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
        fmt.mBytesPerPacket = 2;
        fmt.mFramesPerPacket = 1;
        fmt.mBytesPerFrame = 2;
        fmt.mChannelsPerFrame = 1;
        fmt.mBitsPerChannel = 16;

        disposing_.store(false, std::memory_order_release);
        AudioQueueRef q = nullptr;
        if (AudioQueueNewOutput(&fmt, outputCallback, this, nullptr, nullptr, 0, &q) != noErr || !q) {
            deviceFailed_ = true;
            return false;
        }
        queue_ = q;
        return true;
    }

    void close(bool immediate) {
        AudioQueueRef q = queue_;
        queue_ = nullptr;
        started_ = false;
        if (!q) return;
        disposing_.store(true, std::memory_order_release);
        AudioQueueStop(q, immediate ? true : false);
        AudioQueueDispose(q, true);
        std::lock_guard<std::mutex> lk(mu_);
        inFlight_ = 0;
    }

    AudioQueueRef queue_ = nullptr;
    bool started_ = false;
    bool deviceFailed_ = false;
    std::atomic<bool> disposing_{ false };
    std::mutex mu_;
    std::condition_variable cv_;
    size_t inFlight_ = 0;
};

struct MacTtsRuntime {
    std::mutex cbMu;
    TtsEngine::StateCallback onState;
    uint64_t activePreviewGen = 0;
    TtsEngine::PreviewCallback onPreviewState;
    std::atomic<bool> alive{ true };
    std::atomic<uint64_t> latestGen{ 0 };
    std::mutex cancelMu;
    std::shared_ptr<std::atomic<bool>> activeCloudCancel;
    std::weak_ptr<AudioQueuePcmStreamer> activeStreamer;
    dispatch_queue_t streamQueue = nil;
    // Accessed strictly on main queue:
    AVSpeechSynthesizer* synth = nil;
    id delegate = nil;
    NSArray<AVSpeechSynthesisVoice*>* cachedVoices = nil;
    uint64_t voicesCachedAtMs = 0;
    NSMutableDictionary<NSString*, AVSpeechSynthesisVoice*>* voiceCache = nil;

    dispatch_queue_t ensureStreamQueue() {
        std::lock_guard<std::mutex> lk(cancelMu);
        if (!streamQueue) {
            dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
                DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
            streamQueue = dispatch_queue_create("com.hoverdict.tts.stream", attr);
        }
        return streamQueue;
    }
};

std::mutex& registryMu() {
    static std::mutex m;
    return m;
}

std::unordered_map<const TtsEngine*, std::shared_ptr<MacTtsRuntime>>& runtimeRegistry() {
    static std::unordered_map<const TtsEngine*, std::shared_ptr<MacTtsRuntime>> reg;
    return reg;
}

std::shared_ptr<MacTtsRuntime> lookupRuntime(const TtsEngine* self) {
    std::lock_guard<std::mutex> lk(registryMu());
    auto it = runtimeRegistry().find(self);
    return (it != runtimeRegistry().end()) ? it->second : nullptr;
}

bool isNoveltyOrRoboticVoice(NSString* name, NSString* identifier) {
    if (identifier && [identifier rangeOfString:@".eloquence." options:NSCaseInsensitiveSearch].location != NSNotFound) {
        return true;
    }
    if (!name) return false;
    static NSSet<NSString*>* kNovelty = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        kNovelty = [NSSet setWithArray:@[
            @"Albert", @"Bad News", @"Bahh", @"Bells", @"Boing", @"Bubbles", @"Cellos",
            @"Good News", @"Jester", @"Kathy", @"Organ", @"Ralph", @"Superstar",
            @"Trinoids", @"Whisper", @"Wobble", @"Zarvox", @"Eddy", @"Flo",
            @"Grandma", @"Grandpa", @"Reed", @"Rocko", @"Sandy", @"Shelley"
        ]];
    });
    return [kNovelty containsObject:name];
}

// Main-queue cached voice selector: avoids repeated [AVSpeechSynthesisVoice speechVoices]
// XPC enumeration on the UI thread while refreshing automatically every 60s.
AVSpeechSynthesisVoice* selectBestMacVoiceCached(MacTtsRuntime& rt,
                                                 NSString* langTag,
                                                 const std::string& voiceHint,
                                                 bool exactPreview = false) {
    constexpr uint64_t kVoiceListTtlMs = 60000ULL;
    const uint64_t nowMs = platform::monotonicMs();
    if (!rt.cachedVoices || nowMs < rt.voicesCachedAtMs || (nowMs - rt.voicesCachedAtMs) >= kVoiceListTtlMs) {
        rt.cachedVoices = [AVSpeechSynthesisVoice speechVoices];
        rt.voicesCachedAtMs = nowMs;
        if (rt.voiceCache) [rt.voiceCache removeAllObjects];
    }
    if (!rt.voiceCache) {
        rt.voiceCache = [NSMutableDictionary dictionary];
    }

    NSString* hintNs = voiceHint.empty() ? @"" : ([NSString stringWithUTF8String:voiceHint.c_str()] ?: @"");
    NSString* cacheKey = [NSString stringWithFormat:@"%@|%@|%d", langTag ?: @"", hintNs, exactPreview ? 1 : 0];
    if (AVSpeechSynthesisVoice* cached = rt.voiceCache[cacheKey]) {
        return cached;
    }

    NSArray<AVSpeechSynthesisVoice*>* voices = rt.cachedVoices;
    NSString* langPrefix = [[langTag componentsSeparatedByString:@"-"] firstObject];
    AVSpeechSynthesisVoice* chosen = nil;
    if (hintNs.length > 0) {
        for (AVSpeechSynthesisVoice* v in voices) {
            const BOOL langMatches = (v.language && langPrefix &&
                [[v.language lowercaseString] hasPrefix:[langPrefix lowercaseString]]);
            if (!exactPreview && !langMatches) continue;
            if (v.identifier && [v.identifier caseInsensitiveCompare:hintNs] == NSOrderedSame) {
                chosen = v;
                break;
            }
            if (!chosen &&
                ((v.name && [v.name rangeOfString:hintNs options:NSCaseInsensitiveSearch].location != NSNotFound) ||
                 (v.identifier && [v.identifier rangeOfString:hintNs options:NSCaseInsensitiveSearch].location != NSNotFound))) {
                chosen = v;
            }
        }
    }

    if (!chosen) {
        int bestScore = -1;
        for (AVSpeechSynthesisVoice* v in voices) {
            if (!v.language) continue;
            bool exactLang = ([v.language caseInsensitiveCompare:langTag] == NSOrderedSame);
            bool prefixMatch = (langPrefix && [[v.language lowercaseString] hasPrefix:[langPrefix lowercaseString]]);
            if (!exactLang && !prefixMatch) continue;
            if (isNoveltyOrRoboticVoice(v.name, v.identifier)) continue;

            int score = exactLang ? 100 : 40;
            if (@available(macOS 13.0, *)) {
                if (v.quality == AVSpeechSynthesisVoiceQualityPremium) score += 60;
                else if (v.quality == AVSpeechSynthesisVoiceQualityEnhanced) score += 35;
            } else {
                if (v.quality == AVSpeechSynthesisVoiceQualityEnhanced) score += 35;
            }
            // Prefer natural mainstream Apple voices as tie-breakers
            if (v.name) {
                if ([langTag isEqualToString:@"en-US"] &&
                    ([v.name isEqualToString:@"Samantha"] || [v.name isEqualToString:@"Ava"] || [v.name isEqualToString:@"Zoe"])) {
                    score += 12;
                } else if ([langTag isEqualToString:@"en-GB"] &&
                           ([v.name isEqualToString:@"Daniel"] || [v.name isEqualToString:@"Serena"] || [v.name isEqualToString:@"Stephanie"])) {
                    score += 12;
                } else if ([langTag isEqualToString:@"zh-CN"] &&
                           ([v.name isEqualToString:@"Tingting"] || [v.name isEqualToString:@"Lili"])) {
                    score += 12;
                }
            }
            if (score > bestScore) {
                bestScore = score;
                chosen = v;
            }
        }
    }

    if (!chosen) chosen = [AVSpeechSynthesisVoice voiceWithLanguage:langTag];
    if (chosen) rt.voiceCache[cacheKey] = chosen;
    return chosen;
}

void emitState(const std::shared_ptr<MacTtsRuntime>& rt, uint64_t gen, bool speaking) {
    if (!rt || !rt->alive.load(std::memory_order_acquire) || gen == 0) return;
    TtsEngine::StateCallback cb;
    {
        std::lock_guard<std::mutex> lk(rt->cbMu);
        cb = rt->onState;
    }
    if (cb) cb(gen, speaking);
}

void emitPreviewState(const std::shared_ptr<MacTtsRuntime>& rt,
                      uint64_t gen,
                      bool playing,
                      bool loading,
                      const std::string& error = {}) {
    if (!rt || !rt->alive.load(std::memory_order_acquire) || gen == 0) return;
    TtsEngine::PreviewCallback cb;
    {
        std::lock_guard<std::mutex> lk(rt->cbMu);
        if (rt->activePreviewGen == gen) cb = rt->onPreviewState;
    }
    if (cb) cb(gen, playing, loading, error);
}

float mapMultiplierToAvSpeechRate(double speed) {
    const double s = std::clamp(speed, 0.5, 2.0);
    const float defRate = AVSpeechUtteranceDefaultSpeechRate;
    const float minRate = AVSpeechUtteranceMinimumSpeechRate;
    const float maxRate = AVSpeechUtteranceMaximumSpeechRate;
    float r = defRate;
    if (s < 1.0) {
        const float t = static_cast<float>((1.0 - s) / 0.5); // 0..1 as speed goes 1.0 -> 0.5
        r = defRate - t * (defRate - minRate) * 0.52f;
    } else if (s > 1.0) {
        const float t = static_cast<float>((s - 1.0) / 1.0); // 0..1 as speed goes 1.0 -> 2.0
        r = defRate + t * (maxRate - defRate) * 0.48f;
    }
    return std::clamp(r, minRate, maxRate);
}

std::shared_ptr<std::atomic<bool>> cancelActiveStreamLocked(const std::shared_ptr<MacTtsRuntime>& rt) {
    auto prev = rt->activeCloudCancel;
    if (prev) prev->store(true, std::memory_order_release);
    if (auto sp = rt->activeStreamer.lock()) sp->notifyCancel();
    return prev;
}

} // namespace
} // namespace hoverdict

@interface HoverDictSpeechDelegate : NSObject <AVSpeechSynthesizerDelegate> {
    std::weak_ptr<hoverdict::MacTtsRuntime> _runtime;
}
- (instancetype)initWithRuntime:(std::shared_ptr<hoverdict::MacTtsRuntime>)rt;
@end

@implementation HoverDictSpeechDelegate

- (instancetype)initWithRuntime:(std::shared_ptr<hoverdict::MacTtsRuntime>)rt {
    self = [super init];
    if (self) {
        _runtime = rt;
    }
    return self;
}

- (uint64_t)generationForUtterance:(AVSpeechUtterance*)utterance {
    if ([utterance isKindOfClass:[HoverDictSpeechUtterance class]]) {
        return ((HoverDictSpeechUtterance*)utterance).generation;
    }
    return 0;
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didStartSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer;
    if (auto rt = _runtime.lock()) {
        uint64_t gen = [self generationForUtterance:utterance];
        if (gen == rt->latestGen.load(std::memory_order_acquire)) {
            if ([utterance isKindOfClass:[HoverDictSpeechUtterance class]] && ((HoverDictSpeechUtterance*)utterance).isPreview) {
                hoverdict::emitPreviewState(rt, gen, true, false);
            } else {
                hoverdict::emitState(rt, gen, true);
            }
        }
    }
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didFinishSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer;
    if (auto rt = _runtime.lock()) {
        uint64_t gen = [self generationForUtterance:utterance];
        if ([utterance isKindOfClass:[HoverDictSpeechUtterance class]] && ((HoverDictSpeechUtterance*)utterance).isPreview) {
            hoverdict::emitPreviewState(rt, gen, false, false);
        } else {
            hoverdict::emitState(rt, gen, false);
        }
    }
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didCancelSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer;
    if (auto rt = _runtime.lock()) {
        uint64_t gen = [self generationForUtterance:utterance];
        if ([utterance isKindOfClass:[HoverDictSpeechUtterance class]] && ((HoverDictSpeechUtterance*)utterance).isPreview) {
            hoverdict::emitPreviewState(rt, gen, false, false);
        } else {
            hoverdict::emitState(rt, gen, false);
        }
    }
}

@end

namespace hoverdict {

std::vector<SystemTtsVoiceInfo> enumerateSystemTtsVoices() {
    std::vector<SystemTtsVoiceInfo> out;
    @autoreleasepool {
        NSArray<AVSpeechSynthesisVoice*>* voices = [AVSpeechSynthesisVoice speechVoices];
        for (AVSpeechSynthesisVoice* v in voices) {
            if (!v || !v.language || isNoveltyOrRoboticVoice(v.name, v.identifier)) continue;
            SystemTtsVoiceInfo info;
            info.id = v.identifier ? std::string([v.identifier UTF8String]) : std::string{};
            info.displayName = v.name ? std::string([v.name UTF8String]) : info.id;
            info.language = std::string([v.language UTF8String]);
            if (@available(macOS 10.15, *)) {
                if (v.gender == AVSpeechSynthesisVoiceGenderFemale) info.gender = "Female";
                else if (v.gender == AVSpeechSynthesisVoiceGenderMale) info.gender = "Male";
            }
            if (@available(macOS 13.0, *)) {
                if (v.quality == AVSpeechSynthesisVoiceQualityPremium) info.quality = "Premium";
                else if (v.quality == AVSpeechSynthesisVoiceQualityEnhanced) info.quality = "Enhanced";
            } else if (v.quality == AVSpeechSynthesisVoiceQualityEnhanced) {
                info.quality = "Enhanced";
            }
            if (!info.id.empty() || !info.displayName.empty()) out.push_back(std::move(info));
        }
    }
    auto qualRank = [](const std::string& q) {
        if (q == "Premium") return 0;
        if (q == "Enhanced") return 1;
        return 2;
    };
    std::sort(out.begin(), out.end(), [&](const SystemTtsVoiceInfo& a, const SystemTtsVoiceInfo& b) {
        const std::string la = toLowerAscii(a.language);
        const std::string lb = toLowerAscii(b.language);
        if (la != lb) return la < lb;
        const int qa = qualRank(a.quality), qb = qualRank(b.quality);
        if (qa != qb) return qa < qb;
        return toLowerAscii(a.displayName) < toLowerAscii(b.displayName);
    });
    return out;
}

TtsEngine::TtsEngine() : localRuntime_(std::make_shared<LocalTtsRuntime>()) {}
TtsEngine::~TtsEngine() { stop(); }

void TtsEngine::start(StateCallback onStateChanged) {
    stop();
    auto rt = std::make_shared<MacTtsRuntime>();
    rt->onState = std::move(onStateChanged);
    {
        std::lock_guard<std::mutex> lock(mu_);
        onState_ = rt->onState;
        running_ = true;
    }
    {
        std::lock_guard<std::mutex> lk(registryMu());
        runtimeRegistry()[this] = rt;
    }
    // Defer both AVSpeechSynthesizer and streamQueue initialization until actual playback so standby
    // never spawns macOS's MauiAUSP XPC helper, opens an idle audiomxd session, or creates idle GCD queues.
}

void TtsEngine::stop() {
    std::shared_ptr<MacTtsRuntime> rt;
    {
        std::lock_guard<std::mutex> lock(mu_);
        running_ = false;
        onState_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(registryMu());
        auto it = runtimeRegistry().find(this);
        if (it != runtimeRegistry().end()) {
            rt = std::move(it->second);
            runtimeRegistry().erase(it);
        }
    }
    if (localRuntime_) {
        localRuntime_->stopImmediate();
    }
    if (rt) {
        rt->alive.store(false, std::memory_order_release);
        std::shared_ptr<std::atomic<bool>> cancelToSignal;
        {
            std::lock_guard<std::mutex> lk(rt->cancelMu);
            cancelToSignal = cancelActiveStreamLocked(rt);
        }
        if (cancelToSignal) signalCancel(*cancelToSignal);
        {
            std::lock_guard<std::mutex> lk(rt->cbMu);
            rt->onState = nullptr;
            rt->onPreviewState = nullptr;
            rt->activePreviewGen = 0;
        }
        auto cleanup = ^{
            if (rt->synth) {
                if (rt->synth.isSpeaking || rt->synth.isPaused) {
                    [rt->synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
                }
                rt->synth.delegate = nil;
                rt->synth = nil;
            }
            rt->delegate = nil;
            rt->cachedVoices = nil;
            rt->voiceCache = nil;
        };
        if ([NSThread isMainThread]) cleanup();
        else dispatch_async(dispatch_get_main_queue(), cleanup);
    }
}

void TtsEngine::updateConfig(const std::string& accent, const std::string& voiceHint,
                             double speed, double pitch) {
    std::lock_guard<std::mutex> lock(mu_);
    accent_ = accent.empty() ? "us" : accent;
    voiceHint_ = voiceHint;
    systemSpeed_ = std::clamp(speed, 0.5, 2.0);
    systemPitch_ = std::clamp(pitch, 0.5, 2.0);
}

void TtsEngine::updateCloudConfig(const TtsCloudConfig& cloudCfg) {
    std::lock_guard<std::mutex> lock(mu_);
    cloudCfg_ = cloudCfg;
}

void TtsEngine::updateLocalConfig(const TtsLocalConfig& localCfg) {
    std::shared_ptr<LocalTtsRuntime> unloadRt;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const bool targetChanged = !localCfg_.sameRuntimeTarget(localCfg);
        localCfg_ = localCfg;
        if (targetChanged && localRuntime_ && localRuntime_->isRunning()) {
            localRuntime_->requestAbort();
            unloadRt = localRuntime_;
        }
    }
    if (unloadRt) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            unloadRt->stopImmediate();
        });
    }
}

void TtsEngine::checkLocalIdleUnload(uint64_t nowMs, uint64_t idleTimeoutMs) {
    auto lrt = localRuntime_;
    if (!lrt || !lrt->isRunning()) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        lrt->unloadIfIdle(nowMs, idleTimeoutMs);
    });
}

void TtsEngine::unloadLocalRuntimeAsync() {
    auto lrt = localRuntime_;
    if (!lrt || !lrt->isRunning()) return;
    lrt->requestAbort();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        lrt->stopImmediate();
    });
}

void TtsEngine::unloadLocalRuntimeBlocking() {
    if (localRuntime_) localRuntime_->stopImmediate();
}

bool TtsEngine::isLocalRuntimeRunning() const {
    return localRuntime_ && localRuntime_->isRunning();
}

uint64_t TtsEngine::speakAsync(const std::string& text, const std::string& langHint) {
    std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return 0;

    uint64_t gen = 0;
    std::string accent;
    std::string voiceHint;
    double sysSpeed = 1.0;
    double sysPitch = 1.0;
    TtsCloudConfig cloudSnap;
    TtsLocalConfig localSnap;
    auto localRt = localRuntime_;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return 0;
        gen = ++pendingGen_;
        accent = accent_;
        voiceHint = voiceHint_;
        sysSpeed = systemSpeed_;
        sysPitch = systemPitch_;
        cloudSnap = cloudCfg_;
        localSnap = localCfg_;
    }

    auto rt = lookupRuntime(this);
    if (!rt) return 0;
    rt->latestGen.store(gen, std::memory_order_release);

    auto cloudCancel = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> cancelToSignal;
    {
        std::lock_guard<std::mutex> lk(rt->cancelMu);
        cancelToSignal = cancelActiveStreamLocked(rt);
        rt->activeCloudCancel = cloudCancel;
    }
    if (cancelToSignal) signalCancel(*cancelToSignal);

    std::string textCopy = std::move(trimmed);
    std::string langHintCopy = langHint;
    auto speakSystemOnMain = [rt, gen, textCopy, langHintCopy, accent, voiceHint, sysSpeed, sysPitch]() {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!rt->alive.load(std::memory_order_acquire)) return;
            if (rt->latestGen.load(std::memory_order_acquire) != gen) {
                emitState(rt, gen, false);
                return;
            }

            @autoreleasepool {
                if (!rt->synth) {
                    rt->synth = [[AVSpeechSynthesizer alloc] init];
                    if (!rt->delegate) {
                        rt->delegate = [[HoverDictSpeechDelegate alloc] initWithRuntime:rt];
                    }
                    rt->synth.delegate = rt->delegate;
                }

                if (rt->synth.isSpeaking || rt->synth.isPaused) {
                    [rt->synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
                }

                NSString* nsText = [[NSString alloc] initWithBytes:textCopy.data()
                                                            length:textCopy.size()
                                                          encoding:NSUTF8StringEncoding];
                if (!nsText || nsText.length == 0) {
                    emitState(rt, gen, false);
                    return;
                }

                HoverDictSpeechUtterance* utt = [[HoverDictSpeechUtterance alloc] initWithString:nsText];
                utt.generation = gen;
                utt.rate = mapMultiplierToAvSpeechRate(sysSpeed);
                utt.pitchMultiplier = static_cast<float>(std::clamp(sysPitch, 0.5, 2.0));
                utt.volume = 1.0f;
                const TtsLanguageInfo resolved = resolveTtsLanguage(textCopy, langHintCopy, accent);
                NSString* langTag = [NSString stringWithUTF8String:resolved.bcp47.c_str()] ?: @"en-US";
                AVSpeechSynthesisVoice* voice = selectBestMacVoiceCached(*rt, langTag, voiceHint);
                if (voice) utt.voice = voice;

                [rt->synth speakUtterance:utt];
            }
        });
    };

    auto runStreamingPlayback = [rt, gen, cloudCancel, speakSystemOnMain](
        std::function<TtsStreamResult(TtsPcmChunkCallback)> synthFn,
        const char* kindLabel,
        std::string modelLabel) {
        dispatch_async(rt->ensureStreamQueue(), ^{
            auto isSuperseded = [&]() -> bool {
                return !rt->alive.load(std::memory_order_acquire) ||
                       rt->latestGen.load(std::memory_order_acquire) != gen ||
                       cloudCancel->load(std::memory_order_acquire);
            };
            if (isSuperseded()) {
                emitState(rt, gen, false);
                return;
            }

            auto streamer = std::make_shared<AudioQueuePcmStreamer>();
            {
                std::lock_guard<std::mutex> lk(rt->cancelMu);
                rt->activeStreamer = streamer;
            }

            bool signaledSpeaking = false;
            auto onChunk = [&](const uint8_t* pcm, size_t len, uint32_t sr) -> bool {
                if (isSuperseded()) return false;
                if (!signaledSpeaking) {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (rt->synth && (rt->synth.isSpeaking || rt->synth.isPaused)) {
                            [rt->synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
                        }
                    });
                }
                if (!streamer->pushChunk(pcm, len, sr)) return false;
                if (!signaledSpeaking) {
                    signaledSpeaking = true;
                    emitState(rt, gen, true);
                }
                return true;
            };

            TtsStreamResult res = synthFn(onChunk);
            if (res.ok && !isSuperseded() && !streamer->hasDeviceError()) {
                streamer->drainOrAbort(isSuperseded);
                emitState(rt, gen, false);
                logInfo(std::string(kindLabel) + " OK (" + modelLabel +
                        (res.fromCache ? ", cache 0ms)" :
                            (", TTFA=" + std::to_string(static_cast<int>(res.ttfaMs)) +
                             "ms total=" + std::to_string(static_cast<int>(res.totalMs)) + "ms)")));
                return;
            }

            const bool audioErr = streamer->hasDeviceError();
            streamer->abortImmediate();
            if (isSuperseded() || (!audioErr && res.cancelled)) {
                emitState(rt, gen, false);
                return;
            }
            if (signaledSpeaking) emitState(rt, gen, false);
            if (res.unsupportedLanguage) {
                logInfo(std::string(kindLabel) + " (" + modelLabel +
                        ") skipped unsupported script; using AVSpeechSynthesizer");
            } else {
                const std::string err = audioErr ? "Audio output device error" : res.error;
                logWarn(std::string(kindLabel) + " failed on macOS (" + err +
                        "); falling back to AVSpeechSynthesizer");
            }
            speakSystemOnMain();
        });
    };

    if (cloudSnap.isUsable()) {
        runStreamingPlayback(
            [cloudSnap, textCopy, cloudCancel, langHintCopy](TtsPcmChunkCallback cb) {
                return synthesizeCloudTtsStream(cloudSnap, textCopy, std::move(cb), cloudCancel.get(), "", langHintCopy);
            },
            "Cloud TTS", cloudSnap.model);
        return gen;
    }

    if (localSnap.isUsable() && localRt) {
        runStreamingPlayback(
            [localRt, localSnap, textCopy, cloudCancel, langHintCopy](TtsPcmChunkCallback cb) {
                return localRt->synthesizeStream(localSnap, textCopy, std::move(cb), cloudCancel.get(), "", langHintCopy);
            },
            "Local TTS", localSnap.displayName);
        return gen;
    }

    speakSystemOnMain();
    return gen;
}

uint64_t TtsEngine::previewAsync(const TtsPreviewRequest& req, PreviewCallback onPreviewState) {
    std::string trimmed = trimAscii(req.text);
    if (trimmed.empty()) return 0;

    uint64_t gen = 0;
    auto localRt = localRuntime_;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return 0;
        gen = ++pendingGen_;
    }

    auto rt = lookupRuntime(this);
    if (!rt) return 0;
    {
        std::lock_guard<std::mutex> lk(rt->cbMu);
        rt->activePreviewGen = gen;
        rt->onPreviewState = std::move(onPreviewState);
    }
    rt->latestGen.store(gen, std::memory_order_release);

    auto cloudCancel = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> cancelToSignal;
    {
        std::lock_guard<std::mutex> lk(rt->cancelMu);
        cancelToSignal = cancelActiveStreamLocked(rt);
        rt->activeCloudCancel = cloudCancel;
    }
    if (cancelToSignal) signalCancel(*cancelToSignal);

    if (req.engine == TtsPreviewRequest::Engine::System) {
        std::string textCopy = std::move(trimmed);
        std::string langHintCopy = req.langHint;
        std::string accent = req.accent;
        std::string sysVoice = req.systemVoiceId;
        double sysSpeed = req.systemSpeed;
        double sysPitch = req.systemPitch;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!rt->alive.load(std::memory_order_acquire)) return;
            if (rt->latestGen.load(std::memory_order_acquire) != gen) {
                emitPreviewState(rt, gen, false, false);
                return;
            }
            @autoreleasepool {
                if (!rt->synth) {
                    rt->synth = [[AVSpeechSynthesizer alloc] init];
                    if (!rt->delegate) rt->delegate = [[HoverDictSpeechDelegate alloc] initWithRuntime:rt];
                    rt->synth.delegate = rt->delegate;
                }
                if (rt->synth.isSpeaking || rt->synth.isPaused) {
                    [rt->synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
                }
                NSString* nsText = [[NSString alloc] initWithBytes:textCopy.data()
                                                            length:textCopy.size()
                                                          encoding:NSUTF8StringEncoding];
                if (!nsText || nsText.length == 0) {
                    emitPreviewState(rt, gen, false, false);
                    return;
                }
                HoverDictSpeechUtterance* utt = [[HoverDictSpeechUtterance alloc] initWithString:nsText];
                utt.generation = gen;
                utt.isPreview = YES;
                utt.rate = mapMultiplierToAvSpeechRate(sysSpeed);
                utt.pitchMultiplier = static_cast<float>(std::clamp(sysPitch, 0.5, 2.0));
                utt.volume = 1.0f;
                const TtsLanguageInfo resolved = resolveTtsLanguage(textCopy, langHintCopy, accent);
                NSString* langTag = [NSString stringWithUTF8String:resolved.bcp47.c_str()] ?: @"en-US";
                AVSpeechSynthesisVoice* voice = selectBestMacVoiceCached(*rt, langTag, sysVoice, true);
                if (voice) utt.voice = voice;
                [rt->synth speakUtterance:utt];
            }
        });
        return gen;
    }

    if (req.engine == TtsPreviewRequest::Engine::Cloud && !req.cloudCfg.isUsable()) {
        const std::string err = (req.cloudCfg.apiKey.empty() && !req.cloudCfg.allowEmptyApiKey)
            ? "Enter an API key first to preview this cloud voice"
            : "Cloud TTS endpoint or model is not configured";
        emitPreviewState(rt, gen, false, false, err);
        return gen;
    }
    if (req.engine == TtsPreviewRequest::Engine::Local && (!req.localCfg.isUsable() || !localRt)) {
        emitPreviewState(rt, gen, false, false, "Local neural TTS model is not installed");
        return gen;
    }

    TtsPreviewRequest reqCopy = req;
    reqCopy.text = std::move(trimmed);
    dispatch_async(rt->ensureStreamQueue(), ^{
        auto isSuperseded = [&]() -> bool {
            return !rt->alive.load(std::memory_order_acquire) ||
                   rt->latestGen.load(std::memory_order_acquire) != gen ||
                   cloudCancel->load(std::memory_order_acquire);
        };
        if (isSuperseded()) {
            emitPreviewState(rt, gen, false, false);
            return;
        }
        emitPreviewState(rt, gen, false, true);

        auto streamer = std::make_shared<AudioQueuePcmStreamer>();
        {
            std::lock_guard<std::mutex> lk(rt->cancelMu);
            rt->activeStreamer = streamer;
        }
        bool signaledPlaying = false;
        auto onChunk = [&](const uint8_t* pcm, size_t len, uint32_t sr) -> bool {
            if (isSuperseded()) return false;
            if (!signaledPlaying) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (rt->synth && (rt->synth.isSpeaking || rt->synth.isPaused)) {
                        [rt->synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
                    }
                });
            }
            if (!streamer->pushChunk(pcm, len, sr)) return false;
            if (!signaledPlaying) {
                signaledPlaying = true;
                emitPreviewState(rt, gen, true, false);
            }
            return true;
        };

        TtsStreamResult res = (reqCopy.engine == TtsPreviewRequest::Engine::Cloud)
            ? synthesizeCloudTtsStream(reqCopy.cloudCfg, reqCopy.text, onChunk, cloudCancel.get(), "", reqCopy.langHint)
            : localRt->synthesizeStream(reqCopy.localCfg, reqCopy.text, onChunk, cloudCancel.get(), "", reqCopy.langHint);

        if (res.ok && !isSuperseded() && !streamer->hasDeviceError()) {
            streamer->drainOrAbort(isSuperseded);
            emitPreviewState(rt, gen, false, false);
            return;
        }
        const bool audioErr = streamer->hasDeviceError();
        streamer->abortImmediate();
        if (isSuperseded() || (!audioErr && res.cancelled)) {
            emitPreviewState(rt, gen, false, false);
            return;
        }
        const std::string err = audioErr ? "Audio output device error"
            : (res.error.empty() ? "Preview synthesis failed" : res.error);
        logWarn("TTS Preview failed on macOS: " + err);
        emitPreviewState(rt, gen, false, false, err);
    });
    return gen;
}

void TtsEngine::cancelPlayback() {
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        gen = ++pendingGen_;
    }
    auto rt = lookupRuntime(this);
    if (!rt) return;
    rt->latestGen.store(gen, std::memory_order_release);
    std::shared_ptr<std::atomic<bool>> cancelToSignal;
    {
        std::lock_guard<std::mutex> lk(rt->cancelMu);
        cancelToSignal = cancelActiveStreamLocked(rt);
    }
    if (cancelToSignal) signalCancel(*cancelToSignal);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!rt->alive.load(std::memory_order_acquire)) return;
        if (rt->synth && (rt->synth.isSpeaking || rt->synth.isPaused)) {
            [rt->synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
        }
    });
}

void TtsEngine::workerLoop() {
    // Unused on macOS: AVSpeechSynthesizer executes on the main RunLoop queue,
    // and Cloud/Local PCM streaming executes on MacTtsRuntime's serial GCD queue.
}

} // namespace hoverdict
