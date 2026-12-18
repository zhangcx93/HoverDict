#include "audio/audio_capture.h"
#include "common/log.h"
#include "platform/platform.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <unistd.h>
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

constexpr size_t kHeartbeatSamples20Ms = (kCaptionSampleRate * 20) / 1000;

void extractSampleBufferTo16kMono(CMSampleBufferRef sb, std::vector<int16_t>& outMono) {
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

    std::vector<uint8_t> ablStorage(ablSize);
    auto* abl = reinterpret_cast<AudioBufferList*>(ablStorage.data());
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

    if (isFloat && asbd->mBitsPerChannel == 32) {
        if (!nonInterleaved && abl->mNumberBuffers >= 1 && abl->mBuffers[0].mData) {
            downmixAndResampleFloatTo16kMono(static_cast<const float*>(abl->mBuffers[0].mData),
                                             static_cast<size_t>(numFrames), ch, rate, outMono);
        } else if (nonInterleaved && abl->mNumberBuffers >= 1) {
            const uint32_t useCh = std::min<uint32_t>(abl->mNumberBuffers, 2u);
            std::vector<float> interleaved(static_cast<size_t>(numFrames) * useCh, 0.0f);
            for (uint32_t c = 0; c < useCh; ++c) {
                const auto* plane = static_cast<const float*>(abl->mBuffers[c].mData);
                if (!plane) continue;
                for (CMItemCount i = 0; i < numFrames; ++i) interleaved[static_cast<size_t>(i) * useCh + c] = plane[i];
            }
            downmixAndResampleFloatTo16kMono(interleaved.data(), static_cast<size_t>(numFrames), useCh, rate, outMono);
        }
    } else if (!isFloat && asbd->mBitsPerChannel == 16 && !nonInterleaved &&
               abl->mNumberBuffers >= 1 && abl->mBuffers[0].mData) {
        downmixAndResampleInt16To16kMono(static_cast<const int16_t*>(abl->mBuffers[0].mData),
                                         static_cast<size_t>(numFrames), ch, rate, outMono);
    }

    if (blockBuf) CFRelease(blockBuf);
}

} // namespace

struct AudioCaptureEngine::Impl {
    std::atomic<bool> running{ false };
    std::atomic<bool> paused{ false };
    std::atomic<uint8_t> desiredSource{ static_cast<uint8_t>(AudioCaptureSource::System) };
    std::atomic<float> meterLevel{ 0.0f };
    std::atomic<uint64_t> lastAudioMs{ 0 };
    std::atomic<uint64_t> sessionGen{ 0 };

    dispatch_queue_t audioQueue = nullptr;
    dispatch_source_t heartbeatTimer = nullptr;

    SCStream* scStream = nil;
    HoverDictSysAudioOutput* scOutput = nil;
    AVAudioEngine* micEngine = nil;

    std::mutex cbMu;
    SamplesCallback onSamples;
    ErrorCallback onError;

    Impl() {
        audioQueue = dispatch_queue_create("com.hoverdict.livecaption.audio", DISPATCH_QUEUE_SERIAL);
    }

    ~Impl() {
        stop();
    }

    void emitError(const std::string& msg) {
        ErrorCallback cb;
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
            lastAudioMs.store(platform::monotonicMs(), std::memory_order_release);
        }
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

    void teardownStreamsSync() {
        if (heartbeatTimer) {
            dispatch_source_cancel(heartbeatTimer);
            heartbeatTimer = nullptr;
        }
        if (scStream) {
            SCStream* oldStream = scStream;
            scStream = nil;
            scOutput = nil;
            [oldStream stopCaptureWithCompletionHandler:^(NSError* /*err*/) {}];
        }
        if (micEngine) {
            [micEngine.inputNode removeTapOnBus:0];
            [micEngine stop];
            micEngine = nil;
        }
    }

    void startStreamsOnQueue(uint64_t gen) {
        teardownStreamsSync();
        if (!running.load(std::memory_order_acquire) ||
            paused.load(std::memory_order_acquire) ||
            gen != sessionGen.load(std::memory_order_acquire)) {
            return;
        }

        const auto src = static_cast<AudioCaptureSource>(desiredSource.load(std::memory_order_acquire));
        const bool needSys = (src == AudioCaptureSource::System || src == AudioCaptureSource::Both);
        const bool needMic = (src == AudioCaptureSource::Microphone || src == AudioCaptureSource::Both);

        lastAudioMs.store(platform::monotonicMs(), std::memory_order_release);

        if (needSys) {
            [SCShareableContent getShareableContentExcludingDesktopWindows:YES
                                                       onScreenWindowsOnly:NO
                                                         completionHandler:^(SCShareableContent* content, NSError* err) {
                dispatch_async(audioQueue, ^{
                    if (gen != sessionGen.load(std::memory_order_acquire) || !running.load() || paused.load()) return;
                    if (err || !content || content.displays.count == 0) {
                        emitError(err ? std::string(err.localizedDescription.UTF8String) : "ScreenCaptureKit audio unavailable");
                        return;
                    }
                    SCDisplay* primaryDisp = content.displays.firstObject;
                    NSMutableArray<SCRunningApplication*>* excludedApps = [NSMutableArray array];
                    const pid_t selfPid = getpid();
                    for (SCRunningApplication* app in content.applications) {
                        if (app.processID == selfPid) [excludedApps addObject:app];
                    }

                    SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:primaryDisp
                                                                 excludingApplications:excludedApps
                                                                      exceptingWindows:@[]];
                    SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
                    cfg.capturesAudio = YES;
                    cfg.excludesCurrentProcessAudio = YES;
                    cfg.sampleRate = kCaptionSampleRate;
                    cfg.channelCount = 1;
                    cfg.width = 2;
                    cfg.height = 2;
                    cfg.minimumFrameInterval = CMTimeMake(1, 1);

                    HoverDictSysAudioOutput* outDelegate = [[HoverDictSysAudioOutput alloc] init];
                    outDelegate.onAudioSample = ^(CMSampleBufferRef sb) {
                        std::vector<int16_t> mono;
                        extractSampleBufferTo16kMono(sb, mono);
                        if (!mono.empty()) deliverPcm(mono.data(), mono.size(), true);
                    };
                    outDelegate.onStreamStopped = ^(NSError* stopErr) {
                        if (stopErr && running.load()) {
                            emitError(std::string(stopErr.localizedDescription.UTF8String));
                        }
                    };

                    SCStream* stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:outDelegate];
                    NSError* addErr = nil;
                    if (![stream addStreamOutput:outDelegate type:SCStreamOutputTypeAudio sampleHandlerQueue:audioQueue error:&addErr]) {
                        emitError(addErr ? std::string(addErr.localizedDescription.UTF8String) : "Failed to attach SCStream audio output");
                        return;
                    }
                    scOutput = outDelegate;
                    scStream = stream;
                    [stream startCaptureWithCompletionHandler:^(NSError* startErr) {
                        if (startErr && running.load()) {
                            emitError(std::string(startErr.localizedDescription.UTF8String));
                        }
                    }];
                });
            }];
        }

        if (needMic) {
            AVAudioEngine* eng = [[AVAudioEngine alloc] init];
            AVAudioInputNode* input = eng.inputNode;
            AVAudioFormat* hwFmt = [input outputFormatForBus:0];
            if (hwFmt && hwFmt.sampleRate > 0 && hwFmt.channelCount > 0) {
                [input installTapOnBus:0
                            bufferSize:1024
                                format:hwFmt
                                 block:^(AVAudioPCMBuffer* buffer, AVAudioTime* /*when*/) {
                    if (!buffer || buffer.frameLength == 0) return;
                    const uint32_t rate = static_cast<uint32_t>(std::lround(buffer.format.sampleRate));
                    const uint32_t ch = buffer.format.channelCount;
                    std::vector<int16_t> mono;
                    if (buffer.floatChannelData) {
                        if (buffer.format.interleaved) {
                            downmixAndResampleFloatTo16kMono(buffer.floatChannelData[0], buffer.frameLength, ch, rate, mono);
                        } else {
                            const uint32_t useCh = std::min<uint32_t>(ch, 2u);
                            std::vector<float> ilv(static_cast<size_t>(buffer.frameLength) * useCh);
                            for (uint32_t c = 0; c < useCh; ++c) {
                                for (AVAudioFrameCount i = 0; i < buffer.frameLength; ++i) {
                                    ilv[static_cast<size_t>(i) * useCh + c] = buffer.floatChannelData[c][i];
                                }
                            }
                            downmixAndResampleFloatTo16kMono(ilv.data(), buffer.frameLength, useCh, rate, mono);
                        }
                    } else if (buffer.int16ChannelData && buffer.format.interleaved) {
                        downmixAndResampleInt16To16kMono(buffer.int16ChannelData[0], buffer.frameLength, ch, rate, mono);
                    }
                    if (!mono.empty()) {
                        dispatch_async(audioQueue, ^{
                            deliverPcm(mono.data(), mono.size(), true);
                        });
                    }
                }];
                NSError* micErr = nil;
                if ([eng startAndReturnError:&micErr]) {
                    micEngine = eng;
                } else if (micErr) {
                    [input removeTapOnBus:0];
                    emitError(std::string(micErr.localizedDescription.UTF8String));
                }
            } else {
                emitError("No microphone input available");
            }
        }

        // Idle silence heartbeat so pausing Safari/IINA video immediately flushes trailing speech
        heartbeatTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, audioQueue);
        dispatch_source_set_timer(heartbeatTimer,
                                  dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC),
                                  20 * NSEC_PER_MSEC,
                                  5 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(heartbeatTimer, ^{
            if (!running.load() || paused.load()) return;
            const uint64_t now = platform::monotonicMs();
            if (now - lastAudioMs.load(std::memory_order_acquire) >= 34ULL) {
                static const std::vector<int16_t> kZero(kHeartbeatSamples20Ms, 0);
                deliverPcm(kZero.data(), kZero.size(), false);
            }
        });
        dispatch_resume(heartbeatTimer);
    }

    void rebindAsync() {
        const uint64_t gen = sessionGen.fetch_add(1, std::memory_order_acq_rel) + 1;
        dispatch_async(audioQueue, ^{
            startStreamsOnQueue(gen);
        });
    }

    void stop() {
        running.store(false, std::memory_order_release);
        sessionGen.fetch_add(1, std::memory_order_acq_rel);
        if (audioQueue) {
            dispatch_sync(audioQueue, ^{
                teardownStreamsSync();
            });
        }
        meterLevel.store(0.0f, std::memory_order_release);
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
    impl_->running.store(true, std::memory_order_release);
    impl_->rebindAsync();
    return true;
}

void AudioCaptureEngine::stop() {
    if (impl_) impl_->stop();
}

void AudioCaptureEngine::switchSource(AudioCaptureSource source) {
    if (!impl_) return;
    const uint8_t prev = impl_->desiredSource.exchange(static_cast<uint8_t>(source), std::memory_order_acq_rel);
    if (prev != static_cast<uint8_t>(source) && impl_->running.load(std::memory_order_acquire)) {
        impl_->rebindAsync();
    }
}

void AudioCaptureEngine::setPaused(bool paused) {
    if (!impl_) return;
    const bool prev = impl_->paused.exchange(paused, std::memory_order_acq_rel);
    if (prev != paused && impl_->running.load(std::memory_order_acquire)) {
        if (paused) {
            const uint64_t gen = impl_->sessionGen.fetch_add(1, std::memory_order_acq_rel) + 1;
            (void)gen;
            dispatch_async(impl_->audioQueue, ^{
                impl_->teardownStreamsSync();
                impl_->meterLevel.store(0.0f, std::memory_order_release);
            });
        } else {
            impl_->rebindAsync();
        }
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
