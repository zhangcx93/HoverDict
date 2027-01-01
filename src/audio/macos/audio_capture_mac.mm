#include "audio/audio_capture.h"
#include "audio/macos/audio_meter_wake_mac.h"
#include "common/log.h"
#include "platform/platform.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

@interface HoverDictSysAudioOutput : NSObject <SCStreamOutput, SCStreamDelegate>
@property (nonatomic, copy) void (^onAudioSample)(CMSampleBufferRef sampleBuffer);
@property (nonatomic, copy) void (^onStreamStopped)(NSError* error);
@end

@implementation HoverDictSysAudioOutput
- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type == SCStreamOutputTypeAudio && self.onAudioSample && sampleBuffer && CMSampleBufferIsValid(sampleBuffer)) {
        self.onAudioSample(sampleBuffer);
    }
}
- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    if (self.onStreamStopped) self.onStreamStopped(error);
}
@end

namespace hoverdict {

namespace {

constexpr size_t kMaxSilenceChunkSamples = (kCaptionSampleRate * 80) / 1000;
const void* const kAudioQueueKey = &kAudioQueueKey;

std::string nsErrorUtf8(NSError* err, const char* fallback) {
    if (err && err.localizedDescription) {
        const char* p = [err.localizedDescription UTF8String];
        if (p && *p) return std::string(p);
    }
    return fallback ? std::string(fallback) : std::string("Unknown audio error");
}

struct SampleExtractScratch {
    std::vector<uint8_t> ablStorage;
    std::vector<float> interleavedFloat;
    std::vector<int16_t> interleavedInt16;
};

// Lock-free SPSC interleaved-float ring buffer from CoreAudio real-time tap thread to `audioQueue`.
// Pre-allocated once when opening the microphone engine so the real-time audio callback never hits `malloc`.
struct MicTapRingBuffer {
    std::vector<float> storage;
    size_t capFrames = 0;
    uint32_t channels = 0;
    uint32_t sampleRate = 0;
    std::atomic<size_t> writeFrame{ 0 };
    std::atomic<size_t> readFrame{ 0 };
    std::atomic<bool> drainPending{ false };

    void configure(uint32_t rate, uint32_t ch) {
        sampleRate = rate;
        channels = ch;
        capFrames = std::max<size_t>(rate, 16384u);
        storage.assign(capFrames * std::max<uint32_t>(ch, 1u), 0.0f);
        writeFrame.store(0, std::memory_order_relaxed);
        readFrame.store(0, std::memory_order_relaxed);
        drainPending.store(false, std::memory_order_relaxed);
    }

    size_t pushTapBuffer(AVAudioPCMBuffer* buffer) {
        if (!buffer || buffer.frameLength == 0 || channels == 0 || capFrames == 0) return 0;
        const uint32_t ch = buffer.format.channelCount;
        if (ch != channels) return 0;

        const size_t w = writeFrame.load(std::memory_order_relaxed);
        const size_t r = readFrame.load(std::memory_order_acquire);
        const size_t used = w - r;
        const size_t avail = (used < capFrames) ? (capFrames - used) : 0;
        const size_t nWrite = std::min<size_t>(static_cast<size_t>(buffer.frameLength), avail);
        if (nWrite == 0) return 0;

        const bool interleaved = buffer.format.interleaved;
        if (buffer.floatChannelData) {
            if (interleaved) {
                const float* src = buffer.floatChannelData[0];
                if (!src) return 0;
                const size_t startIdx = w % capFrames;
                const size_t first = std::min<size_t>(nWrite, capFrames - startIdx);
                std::memcpy(storage.data() + startIdx * ch, src, first * ch * sizeof(float));
                if (nWrite > first) {
                    std::memcpy(storage.data(), src + first * ch, (nWrite - first) * ch * sizeof(float));
                }
            } else {
                for (size_t i = 0; i < nWrite; ++i) {
                    float* row = storage.data() + ((w + i) % capFrames) * ch;
                    for (uint32_t c = 0; c < ch; ++c) {
                        const float* plane = buffer.floatChannelData[c];
                        row[c] = plane ? plane[i] : 0.0f;
                    }
                }
            }
        } else if (buffer.int16ChannelData) {
            constexpr float kInvI16 = 1.0f / 32768.0f;
            if (interleaved) {
                const int16_t* src = buffer.int16ChannelData[0];
                if (!src) return 0;
                for (size_t i = 0; i < nWrite; ++i) {
                    float* row = storage.data() + ((w + i) % capFrames) * ch;
                    for (uint32_t c = 0; c < ch; ++c) row[c] = static_cast<float>(src[i * ch + c]) * kInvI16;
                }
            } else {
                for (size_t i = 0; i < nWrite; ++i) {
                    float* row = storage.data() + ((w + i) % capFrames) * ch;
                    for (uint32_t c = 0; c < ch; ++c) {
                        const int16_t* plane = buffer.int16ChannelData[c];
                        row[c] = plane ? (static_cast<float>(plane[i]) * kInvI16) : 0.0f;
                    }
                }
            }
        } else if (buffer.int32ChannelData) {
            constexpr float kInvI32 = 1.0f / 2147483648.0f;
            if (interleaved) {
                const int32_t* src = buffer.int32ChannelData[0];
                if (!src) return 0;
                for (size_t i = 0; i < nWrite; ++i) {
                    float* row = storage.data() + ((w + i) % capFrames) * ch;
                    for (uint32_t c = 0; c < ch; ++c) row[c] = static_cast<float>(src[i * ch + c]) * kInvI32;
                }
            } else {
                for (size_t i = 0; i < nWrite; ++i) {
                    float* row = storage.data() + ((w + i) % capFrames) * ch;
                    for (uint32_t c = 0; c < ch; ++c) {
                        const int32_t* plane = buffer.int32ChannelData[c];
                        row[c] = plane ? (static_cast<float>(plane[i]) * kInvI32) : 0.0f;
                    }
                }
            }
        } else {
            return 0;
        }

        writeFrame.store(w + nWrite, std::memory_order_release);
        return nWrite;
    }
};

void extractSampleBufferTo16kMono(CMSampleBufferRef sb,
                                  StreamingResampler16k& resampler,
                                  SampleExtractScratch& scratch,
                                  std::vector<int16_t>& outMono) {
    outMono.clear();
    CMFormatDescriptionRef fmtDesc = CMSampleBufferGetFormatDescription(sb);
    if (!fmtDesc) return;
    const AudioStreamBasicDescription* asbd = CMAudioFormatDescriptionGetStreamBasicDescription(fmtDesc);
    if (!asbd || asbd->mSampleRate <= 0.0 || asbd->mChannelsPerFrame == 0) return;

    const CMItemCount numFrames = CMSampleBufferGetNumSamples(sb);
    if (numFrames <= 0) return;

    size_t ablSize = 0;
    if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
            sb, &ablSize, nullptr, 0, nullptr, nullptr, 0, nullptr) != noErr || ablSize == 0) {
        return;
    }

    if (scratch.ablStorage.size() < ablSize) scratch.ablStorage.resize(ablSize);
    auto* abl = reinterpret_cast<AudioBufferList*>(scratch.ablStorage.data());
    CMBlockBufferRef blockBuf = nullptr;
    if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
            sb, nullptr, abl, ablSize, nullptr, nullptr,
            kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &blockBuf) != noErr) {
        return;
    }

    const uint32_t rate = static_cast<uint32_t>(std::lround(asbd->mSampleRate));
    const uint32_t ch = asbd->mChannelsPerFrame;
    const bool isFloat = (asbd->mFormatFlags & kAudioFormatFlagIsFloat) != 0;
    const bool nonInterleaved = (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
    const size_t nFrames = static_cast<size_t>(numFrames);

    if (isFloat && asbd->mBitsPerChannel == 32) {
        if (!nonInterleaved && abl->mNumberBuffers >= 1 && abl->mBuffers[0].mData) {
            resampler.processFloat(static_cast<const float*>(abl->mBuffers[0].mData),
                                   nFrames, ch, rate, outMono);
        } else if (nonInterleaved && abl->mNumberBuffers >= 1) {
            const uint32_t useCh = std::min<uint32_t>(abl->mNumberBuffers, ch);
            const size_t total = nFrames * useCh;
            if (useCh == 1u && abl->mBuffers[0].mData) {
                resampler.processFloat(static_cast<const float*>(abl->mBuffers[0].mData),
                                       nFrames, 1u, rate, outMono);
            } else if (useCh == 2u && abl->mBuffers[0].mData && abl->mBuffers[1].mData) {
                scratch.interleavedFloat.resize(total);
                const auto* p0 = static_cast<const float*>(abl->mBuffers[0].mData);
                const auto* p1 = static_cast<const float*>(abl->mBuffers[1].mData);
                float* dst = scratch.interleavedFloat.data();
                for (size_t i = 0; i < nFrames; ++i) {
                    dst[i * 2] = p0[i];
                    dst[i * 2 + 1] = p1[i];
                }
                resampler.processFloat(dst, nFrames, 2u, rate, outMono);
            } else if (useCh > 0u) {
                scratch.interleavedFloat.assign(total, 0.0f);
                for (uint32_t c = 0; c < useCh; ++c) {
                    const auto* plane = static_cast<const float*>(abl->mBuffers[c].mData);
                    if (!plane) continue;
                    for (size_t i = 0; i < nFrames; ++i) scratch.interleavedFloat[i * useCh + c] = plane[i];
                }
                resampler.processFloat(scratch.interleavedFloat.data(), nFrames, useCh, rate, outMono);
            }
        }
    } else if (!isFloat && asbd->mBitsPerChannel == 16 && abl->mNumberBuffers >= 1) {
        if (!nonInterleaved && abl->mBuffers[0].mData) {
            resampler.processInt16(static_cast<const int16_t*>(abl->mBuffers[0].mData),
                                   nFrames, ch, rate, outMono);
        } else if (nonInterleaved) {
            const uint32_t useCh = std::min<uint32_t>(abl->mNumberBuffers, ch);
            const size_t total = nFrames * useCh;
            if (useCh == 1u && abl->mBuffers[0].mData) {
                resampler.processInt16(static_cast<const int16_t*>(abl->mBuffers[0].mData),
                                       nFrames, 1u, rate, outMono);
            } else if (useCh == 2u && abl->mBuffers[0].mData && abl->mBuffers[1].mData) {
                scratch.interleavedInt16.resize(total);
                const auto* p0 = static_cast<const int16_t*>(abl->mBuffers[0].mData);
                const auto* p1 = static_cast<const int16_t*>(abl->mBuffers[1].mData);
                int16_t* dst = scratch.interleavedInt16.data();
                for (size_t i = 0; i < nFrames; ++i) {
                    dst[i * 2] = p0[i];
                    dst[i * 2 + 1] = p1[i];
                }
                resampler.processInt16(dst, nFrames, 2u, rate, outMono);
            } else if (useCh > 0u) {
                scratch.interleavedInt16.assign(total, 0);
                for (uint32_t c = 0; c < useCh; ++c) {
                    const auto* plane = static_cast<const int16_t*>(abl->mBuffers[c].mData);
                    if (!plane) continue;
                    for (size_t i = 0; i < nFrames; ++i) scratch.interleavedInt16[i * useCh + c] = plane[i];
                }
                resampler.processInt16(scratch.interleavedInt16.data(), nFrames, useCh, rate, outMono);
            }
        }
    } else if (!isFloat && asbd->mBitsPerChannel == 32 && abl->mNumberBuffers >= 1) {
        constexpr float kInvI32 = 1.0f / 2147483648.0f;
        if (!nonInterleaved && abl->mBuffers[0].mData) {
            const auto* src = static_cast<const int32_t*>(abl->mBuffers[0].mData);
            const size_t total = nFrames * ch;
            scratch.interleavedFloat.resize(total);
            for (size_t i = 0; i < total; ++i) scratch.interleavedFloat[i] = static_cast<float>(src[i]) * kInvI32;
            resampler.processFloat(scratch.interleavedFloat.data(), nFrames, ch, rate, outMono);
        } else if (nonInterleaved) {
            const uint32_t useCh = std::min<uint32_t>(abl->mNumberBuffers, ch);
            if (useCh > 0u) {
                scratch.interleavedFloat.assign(nFrames * useCh, 0.0f);
                for (uint32_t c = 0; c < useCh; ++c) {
                    const auto* plane = static_cast<const int32_t*>(abl->mBuffers[c].mData);
                    if (!plane) continue;
                    for (size_t i = 0; i < nFrames; ++i) {
                        scratch.interleavedFloat[i * useCh + c] = static_cast<float>(plane[i]) * kInvI32;
                    }
                }
                resampler.processFloat(scratch.interleavedFloat.data(), nFrames, useCh, rate, outMono);
            }
        }
    }

    if (blockBuf) CFRelease(blockBuf);
}

} // namespace

struct AudioCaptureCore : std::enable_shared_from_this<AudioCaptureCore> {
    std::atomic<bool> running{ false };
    std::atomic<bool> paused{ false };
    std::atomic<uint8_t> desiredSource{ static_cast<uint8_t>(AudioCaptureSource::System) };
    std::atomic<float> meterLevel{ 0.0f };
    std::atomic<uint64_t> sessionGen{ 0 };
    std::atomic<bool> alive{ true };

    dispatch_queue_t audioQueue = nullptr;
    dispatch_source_t heartbeatTimer = nullptr;

    SCStream* scStream = nil;
    HoverDictSysAudioOutput* scOutput = nil;
    AVAudioEngine* micEngine = nil;
    id micConfigObserver = nil;

    // Owned and mutated exclusively on serial `audioQueue`:
    uint64_t micSubGen = 0;
    StreamingResampler16k sysResampler;
    SampleExtractScratch sysExtractScratch;
    std::vector<int16_t> sysMonoScratch;
    std::shared_ptr<MicTapRingBuffer> micRing;
    StreamingResampler16k micResampler;
    std::vector<float> micInterleavedScratch;
    std::vector<int16_t> micMonoScratch;
    DualStreamAudioMixer16k mixer;
    IdleSilencePacer16k silencePacer;
    std::vector<int16_t> mixScratch;

    std::mutex cbMu;
    AudioCaptureEngine::SamplesCallback onSamples;
    AudioCaptureEngine::ErrorCallback onError;

    AudioCaptureCore() {
        audioQueue = dispatch_queue_create("com.hoverdict.livecaption.audio", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(audioQueue, kAudioQueueKey, this, nullptr);
    }

    ~AudioCaptureCore() {
        alive.store(false, std::memory_order_release);
    }

    void emitError(const std::string& msg) {
        AudioCaptureEngine::ErrorCallback cb;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            cb = onError;
        }
        if (cb) cb(msg);
    }

    void deliverPcm(const int16_t* pcm, size_t count, bool updateTimestamp) {
        if (!pcm || count == 0 || !running.load(std::memory_order_acquire) ||
            paused.load(std::memory_order_acquire)) {
            return;
        }
        if (updateTimestamp) {
            silencePacer.onRealSamples(platform::monotonicMs(), count);
        }
        const float prev = meterLevel.load(std::memory_order_relaxed);
        const float smoothed = smoothPcm16MeterLevel(prev, pcm, count);
        meterLevel.store(smoothed, std::memory_order_release);
        notifyMacCaptionMeterAudible(smoothed);

        AudioCaptureEngine::SamplesCallback cb;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            cb = onSamples;
        }
        if (cb) cb(pcm, count, smoothed);
    }

    void onStreamPacketOnQueue(const int16_t* mono, size_t count, bool isMic) {
        if (!mono || count == 0 || !running.load(std::memory_order_acquire) ||
            paused.load(std::memory_order_acquire)) {
            return;
        }
        const bool sysOn = (scStream != nil);
        const bool micOn = (micEngine != nil);
        if (sysOn && micOn) {
            const uint64_t now = platform::monotonicMs();
            if (isMic) mixer.pushMic(mono, count, now);
            else       mixer.pushSystem(mono, count, now);
            mixer.drainReady(now, true, true, mixScratch);
            if (!mixScratch.empty()) {
                deliverPcm(mixScratch.data(), mixScratch.size(), true);
            }
        } else {
            deliverPcm(mono, count, true);
        }
    }

    void drainMicRingOnQueue(uint64_t expectedSessionGen, uint64_t expectedMicGen) {
        if (!alive.load(std::memory_order_acquire) ||
            !running.load(std::memory_order_acquire) ||
            paused.load(std::memory_order_acquire) ||
            expectedSessionGen != sessionGen.load(std::memory_order_acquire) ||
            expectedMicGen != micSubGen ||
            micEngine == nil || !micRing) {
            return;
        }
        micRing->drainPending.store(false, std::memory_order_release);
        const size_t r = micRing->readFrame.load(std::memory_order_relaxed);
        const size_t w = micRing->writeFrame.load(std::memory_order_acquire);
        const size_t avail = std::min<size_t>(w - r, micRing->capFrames);
        if (avail == 0 || micRing->channels == 0 || micRing->sampleRate == 0) return;

        const uint32_t ch = micRing->channels;
        micInterleavedScratch.resize(avail * ch);
        const size_t startIdx = r % micRing->capFrames;
        const size_t firstFrames = std::min<size_t>(avail, micRing->capFrames - startIdx);
        std::memcpy(micInterleavedScratch.data(),
                    micRing->storage.data() + startIdx * ch,
                    firstFrames * ch * sizeof(float));
        if (avail > firstFrames) {
            std::memcpy(micInterleavedScratch.data() + firstFrames * ch,
                        micRing->storage.data(),
                        (avail - firstFrames) * ch * sizeof(float));
        }
        micRing->readFrame.store(r + avail, std::memory_order_release);

        micMonoScratch.clear();
        micResampler.processFloat(micInterleavedScratch.data(), avail, ch, micRing->sampleRate, micMonoScratch);
        if (!micMonoScratch.empty()) {
            onStreamPacketOnQueue(micMonoScratch.data(), micMonoScratch.size(), /*isMic=*/true);
        }
    }

    void teardownMicOnQueue() {
        ++micSubGen;
        if (micConfigObserver) {
            [[NSNotificationCenter defaultCenter] removeObserver:micConfigObserver];
            micConfigObserver = nil;
        }
        if (micEngine) {
            [micEngine.inputNode removeTapOnBus:0];
            [micEngine stop];
            micEngine = nil;
        }
        micRing.reset();
        micResampler.reset();
        mixer.micFifo.clear();
        mixer.lastMicPushMs = 0;
        mixer.micCoveredUntilMs = 0;
    }

    void teardownSysOnQueue() {
        if (scOutput) {
            scOutput.onAudioSample = nil;
            scOutput.onStreamStopped = nil;
        }
        if (scStream) {
            SCStream* oldStream = scStream;
            scStream = nil;
            scOutput = nil;
            [oldStream stopCaptureWithCompletionHandler:^(NSError* /*err*/) {}];
        } else {
            scOutput = nil;
        }
        sysResampler.reset();
        mixer.sysFifo.clear();
        mixer.lastSysPushMs = 0;
        mixer.sysCoveredUntilMs = 0;
    }

    void teardownStreamsSync() {
        if (heartbeatTimer) {
            dispatch_source_cancel(heartbeatTimer);
            heartbeatTimer = nullptr;
        }
        teardownSysOnQueue();
        teardownMicOnQueue();
        mixer.reset();
        silencePacer.reset(0);
    }

    void startMicOnQueue(uint64_t gen) {
        teardownMicOnQueue();
        const uint64_t curMicGen = micSubGen;

        AVAudioEngine* eng = [[AVAudioEngine alloc] init];
        AVAudioInputNode* input = eng.inputNode;
        AVAudioFormat* hwFmt = [input outputFormatForBus:0];
        if (!hwFmt || hwFmt.sampleRate <= 0 || hwFmt.channelCount == 0) {
            emitError("No microphone input available");
            return;
        }

        // Request standard float32 at the hardware rate & full channel count so 24/32-bit integer USB
        // interfaces convert cleanly in AVAudioInputNode instead of delivering null float/int16 buffers.
        AVAudioFormat* tapFmt = nil;
        if (hwFmt.channelLayout != nil) {
            tapFmt = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:hwFmt.sampleRate
                                                               channelLayout:hwFmt.channelLayout];
        }
        if (!tapFmt) {
            tapFmt = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:hwFmt.sampleRate
                                                                    channels:hwFmt.channelCount];
        }
        if (!tapFmt) {
            tapFmt = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
                                                      sampleRate:hwFmt.sampleRate
                                                        channels:hwFmt.channelCount
                                                     interleaved:NO];
        }
        if (!tapFmt || tapFmt.sampleRate <= 0 || tapFmt.channelCount == 0) {
            tapFmt = hwFmt;
        }

        auto ring = std::make_shared<MicTapRingBuffer>();
        const uint32_t tapRate = static_cast<uint32_t>(std::lround(tapFmt.sampleRate));
        ring->configure(tapRate, tapFmt.channelCount);
        micInterleavedScratch.reserve(4800u * tapFmt.channelCount);
        micMonoScratch.reserve(2048u);

        std::weak_ptr<AudioCaptureCore> weakSelf = shared_from_this();
        dispatch_queue_t q = audioQueue;
        AVAudioNodeTapBlock tapBlock = ^(AVAudioPCMBuffer* buffer, AVAudioTime* /*when*/) {
            if (!buffer || buffer.frameLength == 0) return;
            if (ring->pushTapBuffer(buffer) == 0) return;
            if (!ring->drainPending.exchange(true, std::memory_order_acq_rel)) {
                dispatch_async(q, ^{
                    auto s = weakSelf.lock();
                    if (!s || !s->alive.load(std::memory_order_acquire)) return;
                    if (gen != s->sessionGen.load(std::memory_order_acquire)) return;
                    s->drainMicRingOnQueue(gen, curMicGen);
                });
            }
        };

        bool tapInstalled = false;
        @try {
            [input installTapOnBus:0 bufferSize:1024 format:tapFmt block:tapBlock];
            tapInstalled = true;
        } @catch (NSException* ex) {
            if (tapFmt != hwFmt) {
                @try {
                    ring->configure(static_cast<uint32_t>(std::lround(hwFmt.sampleRate)), hwFmt.channelCount);
                    [input installTapOnBus:0 bufferSize:1024 format:hwFmt block:tapBlock];
                    tapInstalled = true;
                } @catch (NSException* ex2) {
                    const char* reason = ex2.reason ? [ex2.reason UTF8String] : nullptr;
                    emitError(reason ? std::string(reason) : "Failed to install microphone audio tap");
                }
            } else {
                const char* reason = ex.reason ? [ex.reason UTF8String] : nullptr;
                emitError(reason ? std::string(reason) : "Failed to install microphone audio tap");
            }
        }

        if (!tapInstalled) return;

        NSError* micErr = nil;
        if ([eng startAndReturnError:&micErr]) {
            micRing = ring;
            micEngine = eng;
            micConfigObserver = [[NSNotificationCenter defaultCenter]
                addObserverForName:AVAudioEngineConfigurationChangeNotification
                            object:eng
                             queue:nil
                        usingBlock:^(NSNotification* /*note*/) {
                            dispatch_async(q, ^{
                                auto cur = weakSelf.lock();
                                if (!cur || !cur->alive.load(std::memory_order_acquire)) return;
                                if (!cur->running.load(std::memory_order_acquire) ||
                                    cur->paused.load(std::memory_order_acquire) ||
                                    gen != cur->sessionGen.load(std::memory_order_acquire) ||
                                    curMicGen != cur->micSubGen) {
                                    return;
                                }
                                const auto curSrc = static_cast<AudioCaptureSource>(
                                    cur->desiredSource.load(std::memory_order_acquire));
                                if (curSrc == AudioCaptureSource::Microphone || curSrc == AudioCaptureSource::Both) {
                                    logInfo("macOS AVAudioEngine configuration changed — rebinding microphone stream");
                                    cur->startMicOnQueue(gen);
                                }
                            });
                        }];
        } else {
            [input removeTapOnBus:0];
            emitError(nsErrorUtf8(micErr, "Failed to start microphone capture"));
        }
    }

    void startStreamsOnQueue(uint64_t gen) {
        teardownStreamsSync();
        if (!alive.load(std::memory_order_acquire) ||
            !running.load(std::memory_order_acquire) ||
            paused.load(std::memory_order_acquire) ||
            gen != sessionGen.load(std::memory_order_acquire)) {
            return;
        }

        const auto src = static_cast<AudioCaptureSource>(desiredSource.load(std::memory_order_acquire));
        const bool needSys = (src == AudioCaptureSource::System || src == AudioCaptureSource::Both);
        const bool needMic = (src == AudioCaptureSource::Microphone || src == AudioCaptureSource::Both);

        silencePacer.reset(platform::monotonicMs());
        std::weak_ptr<AudioCaptureCore> weakSelf = shared_from_this();
        dispatch_queue_t q = audioQueue;

        if (needSys) {
            [SCShareableContent getShareableContentExcludingDesktopWindows:YES
                                                       onScreenWindowsOnly:NO
                                                         completionHandler:^(SCShareableContent* content, NSError* err) {
                auto self = weakSelf.lock();
                if (!self || !self->alive.load(std::memory_order_acquire)) return;
                dispatch_async(q, ^{
                    auto s = weakSelf.lock();
                    if (!s || !s->alive.load(std::memory_order_acquire)) return;
                    if (gen != s->sessionGen.load(std::memory_order_acquire) ||
                        !s->running.load(std::memory_order_acquire) ||
                        s->paused.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (err || !content || content.displays.count == 0) {
                        s->emitError(nsErrorUtf8(err, "ScreenCaptureKit audio unavailable"));
                        return;
                    }
                    SCDisplay* primaryDisp = content.displays.firstObject;
                    // IMPORTANT: Keep an empty visual exclusion filter (`excludingWindows:@[]`) for
                    // audio-only capture! `cfg.excludesCurrentProcessAudio = YES` already excludes our
                    // own audio cleanly inside coreaudiod, whereas passing `excludingApplications` into
                    // `SCContentFilter` disables WindowServer's direct scanout fast path and forces a
                    // full-screen per-window exclusion composite pass at video framerate (+30%+ WindowServer CPU).
                    SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:primaryDisp
                                                                      excludingWindows:@[]];
                    SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
                    cfg.capturesAudio = YES;
                    cfg.excludesCurrentProcessAudio = YES;
                    cfg.sampleRate = 48000;
                    cfg.channelCount = 2;
                    cfg.width = 2;
                    cfg.height = 2;
                    cfg.showsCursor = NO;
                    cfg.queueDepth = 1;
                    cfg.minimumFrameInterval = CMTimeMake(60, 1);

                    HoverDictSysAudioOutput* outDelegate = [[HoverDictSysAudioOutput alloc] init];
                    outDelegate.onAudioSample = ^(CMSampleBufferRef sb) {
                        auto cur = weakSelf.lock();
                        if (!cur || !cur->alive.load(std::memory_order_acquire)) return;
                        if (gen != cur->sessionGen.load(std::memory_order_acquire) ||
                            !cur->running.load(std::memory_order_acquire) ||
                            cur->paused.load(std::memory_order_acquire) ||
                            cur->scStream == nil) {
                            return;
                        }
                        extractSampleBufferTo16kMono(sb, cur->sysResampler, cur->sysExtractScratch, cur->sysMonoScratch);
                        if (!cur->sysMonoScratch.empty()) {
                            cur->onStreamPacketOnQueue(cur->sysMonoScratch.data(), cur->sysMonoScratch.size(), /*isMic=*/false);
                        }
                    };
                    outDelegate.onStreamStopped = ^(NSError* stopErr) {
                        dispatch_async(q, ^{
                            auto cur = weakSelf.lock();
                            if (!cur || !cur->alive.load(std::memory_order_acquire)) return;
                            if (gen != cur->sessionGen.load(std::memory_order_acquire) ||
                                !cur->running.load(std::memory_order_acquire) ||
                                cur->paused.load(std::memory_order_acquire)) {
                                return;
                            }
                            if (cur->scOutput == outDelegate) {
                                cur->scOutput.onAudioSample = nil;
                                cur->scOutput.onStreamStopped = nil;
                                cur->scOutput = nil;
                                cur->scStream = nil;
                                cur->sysResampler.reset();
                                cur->mixer.sysFifo.clear();
                                cur->mixer.lastSysPushMs = 0;
                                cur->mixer.sysCoveredUntilMs = 0;
                            }
                            if (stopErr) {
                                logWarn("macOS SCStream stopped (" +
                                        nsErrorUtf8(stopErr, "ScreenCaptureKit audio stream stopped") +
                                        ") — scheduling rebind");
                            }
                            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 800 * NSEC_PER_MSEC), q, ^{
                                auto s2 = weakSelf.lock();
                                if (!s2 || !s2->alive.load(std::memory_order_acquire)) return;
                                if (gen == s2->sessionGen.load(std::memory_order_acquire) &&
                                    s2->running.load(std::memory_order_acquire) &&
                                    !s2->paused.load(std::memory_order_acquire)) {
                                    s2->rebindAsync();
                                }
                            });
                        });
                    };

                    SCStream* stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:outDelegate];
                    NSError* addErr = nil;
                    if (![stream addStreamOutput:outDelegate type:SCStreamOutputTypeAudio sampleHandlerQueue:q error:&addErr]) {
                        s->emitError(nsErrorUtf8(addErr, "Failed to attach SCStream audio output"));
                        return;
                    }
                    s->scOutput = outDelegate;
                    s->scStream = stream;
                    [stream startCaptureWithCompletionHandler:^(NSError* startErr) {
                        if (!startErr) return;
                        dispatch_async(q, ^{
                            auto cur = weakSelf.lock();
                            if (!cur || !cur->alive.load(std::memory_order_acquire)) return;
                            if (gen == cur->sessionGen.load(std::memory_order_acquire) && cur->scStream == stream) {
                                cur->scOutput = nil;
                                cur->scStream = nil;
                                cur->sysResampler.reset();
                            }
                            if (cur->running.load(std::memory_order_acquire)) {
                                cur->emitError(nsErrorUtf8(startErr, "Failed to start ScreenCaptureKit audio"));
                            }
                        });
                    }];
                });
            }];
        }

        if (needMic) {
            startMicOnQueue(gen);
        }

        // Exact 1.0x wall-clock idle silence heartbeat (plus Both-mode tail flush when loopback pauses)
        heartbeatTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
        dispatch_source_set_timer(heartbeatTimer,
                                  dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
                                  50 * NSEC_PER_MSEC,
                                  15 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(heartbeatTimer, ^{
            auto s = weakSelf.lock();
            if (!s || !s->alive.load(std::memory_order_acquire) ||
                !s->running.load(std::memory_order_acquire) ||
                s->paused.load(std::memory_order_acquire)) {
                return;
            }
            const uint64_t now = platform::monotonicMs();
            if (s->scStream != nil && s->micEngine != nil) {
                s->mixer.drainReady(now, true, true, s->mixScratch);
                if (!s->mixScratch.empty()) {
                    s->deliverPcm(s->mixScratch.data(), s->mixScratch.size(), true);
                    return;
                }
            }
            if (size_t silN = s->silencePacer.pollSilenceSamples(now); silN > 0) {
                static const std::vector<int16_t> kZero(kMaxSilenceChunkSamples, 0);
                s->deliverPcm(kZero.data(), std::min(silN, kZero.size()), false);
            }
        });
        dispatch_resume(heartbeatTimer);
    }

    void rebindAsync() {
        const uint64_t gen = sessionGen.fetch_add(1, std::memory_order_acq_rel) + 1;
        std::weak_ptr<AudioCaptureCore> weakSelf = shared_from_this();
        dispatch_async(audioQueue, ^{
            if (auto s = weakSelf.lock()) s->startStreamsOnQueue(gen);
        });
    }

    void stop() {
        running.store(false, std::memory_order_release);
        sessionGen.fetch_add(1, std::memory_order_acq_rel);
        if (audioQueue) {
            if (dispatch_get_specific(kAudioQueueKey) == this) {
                teardownStreamsSync();
            } else {
                dispatch_sync(audioQueue, ^{
                    teardownStreamsSync();
                });
            }
        }
        meterLevel.store(0.0f, std::memory_order_release);
    }
};

struct AudioCaptureEngine::Impl {
    std::shared_ptr<AudioCaptureCore> core = std::make_shared<AudioCaptureCore>();

    ~Impl() {
        if (core) {
            core->alive.store(false, std::memory_order_release);
            core->stop();
        }
    }
};

AudioCaptureEngine::AudioCaptureEngine() : impl_(std::make_unique<Impl>()) {}
AudioCaptureEngine::~AudioCaptureEngine() { stop(); }

bool AudioCaptureEngine::start(AudioCaptureSource source, SamplesCallback onSamples, ErrorCallback onError) {
    stop();
    auto& core = impl_->core;
    {
        std::lock_guard<std::mutex> lk(core->cbMu);
        core->onSamples = std::move(onSamples);
        core->onError = std::move(onError);
    }
    core->desiredSource.store(static_cast<uint8_t>(source), std::memory_order_release);
    core->paused.store(false, std::memory_order_release);
    core->running.store(true, std::memory_order_release);
    core->rebindAsync();
    return true;
}

void AudioCaptureEngine::stop() {
    if (impl_ && impl_->core) impl_->core->stop();
}

void AudioCaptureEngine::switchSource(AudioCaptureSource source) {
    if (!impl_ || !impl_->core) return;
    auto& core = impl_->core;
    const uint8_t prev = core->desiredSource.exchange(static_cast<uint8_t>(source), std::memory_order_acq_rel);
    if (prev != static_cast<uint8_t>(source) && core->running.load(std::memory_order_acquire)) {
        core->rebindAsync();
    }
}

void AudioCaptureEngine::setPaused(bool paused) {
    if (!impl_ || !impl_->core) return;
    auto& core = impl_->core;
    const bool prev = core->paused.exchange(paused, std::memory_order_acq_rel);
    if (prev != paused && core->running.load(std::memory_order_acquire)) {
        if (paused) {
            core->sessionGen.fetch_add(1, std::memory_order_acq_rel);
            std::weak_ptr<AudioCaptureCore> weakCore = core;
            dispatch_async(core->audioQueue, ^{
                if (auto s = weakCore.lock()) {
                    s->teardownStreamsSync();
                    s->meterLevel.store(0.0f, std::memory_order_release);
                }
            });
        } else {
            core->rebindAsync();
        }
    }
}

bool AudioCaptureEngine::isRunning() const {
    return impl_ && impl_->core && impl_->core->running.load(std::memory_order_acquire);
}

bool AudioCaptureEngine::isPaused() const {
    return impl_ && impl_->core && impl_->core->paused.load(std::memory_order_acquire);
}

AudioCaptureSource AudioCaptureEngine::activeSource() const {
    return (impl_ && impl_->core)
        ? static_cast<AudioCaptureSource>(impl_->core->desiredSource.load(std::memory_order_acquire))
        : AudioCaptureSource::System;
}

float AudioCaptureEngine::currentMeterLevel() const {
    return (impl_ && impl_->core) ? impl_->core->meterLevel.load(std::memory_order_acquire) : 0.0f;
}

} // namespace hoverdict
