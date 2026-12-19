#include "audio/tts_engine.h"
#include "common/log.h"
#include "common/utf8.h"

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

@interface HoverDictSpeechUtterance : AVSpeechUtterance
@property (nonatomic, assign) uint64_t generation;
@end

@implementation HoverDictSpeechUtterance
@end

namespace hoverdict {
namespace {

struct MacTtsRuntime {
    std::mutex cbMu;
    TtsEngine::StateCallback onState;
    std::atomic<bool> alive{ true };
    std::atomic<uint64_t> latestGen{ 0 };
    std::mutex cancelMu;
    std::shared_ptr<std::atomic<bool>> activeCloudCancel;
    // Accessed strictly on main queue:
    AVSpeechSynthesizer* synth = nil;
    AVAudioPlayer* cloudPlayer = nil;
    uint64_t cloudPlayerGen = 0;
    id delegate = nil;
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

NSString* detectLanguageTagForText(const std::string& text, const std::string& accent) {
    int cjk = 0, kana = 0, hangul = 0, cyrillic = 0, arabic = 0, latin = 0;
    for (size_t pos = 0; pos < text.size(); ) {
        uint32_t cp = decodeUtf8Codepoint(text, pos);
        if ((cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF)) ++kana;
        else if ((cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0x1100 && cp <= 0x11FF)) ++hangul;
        else if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF)) ++cjk;
        else if (cp >= 0x0400 && cp <= 0x04FF) ++cyrillic;
        else if (cp >= 0x0600 && cp <= 0x06FF) ++arabic;
        else if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= 0x00C0 && cp <= 0x024F)) ++latin;
    }
    if (kana > 0) return @"ja-JP";
    if (hangul > 0 && hangul >= latin) return @"ko-KR";
    if (cjk > 0 && cjk * 2 >= latin) return @"zh-CN";
    if (cyrillic > 0 && cyrillic >= latin) return @"ru-RU";
    if (arabic > 0 && arabic >= latin) return @"ar-SA";
    if (hasTurkishSpecificChars(text)) return @"tr-TR";
    return (toLowerAscii(accent) == "uk") ? @"en-GB" : @"en-US";
}

AVSpeechSynthesisVoice* selectBestMacVoice(NSString* langTag, const std::string& voiceHint) {
    NSArray<AVSpeechSynthesisVoice*>* voices = [AVSpeechSynthesisVoice speechVoices];
    NSString* langPrefix = [[langTag componentsSeparatedByString:@"-"] firstObject];
    if (!voiceHint.empty()) {
        NSString* hintNs = [NSString stringWithUTF8String:voiceHint.c_str()];
        if (hintNs && hintNs.length > 0) {
            for (AVSpeechSynthesisVoice* v in voices) {
                if (v.language && langPrefix &&
                    ![[v.language lowercaseString] hasPrefix:[langPrefix lowercaseString]]) {
                    continue;
                }
                if ((v.name && [v.name rangeOfString:hintNs options:NSCaseInsensitiveSearch].location != NSNotFound) ||
                    (v.identifier && [v.identifier rangeOfString:hintNs options:NSCaseInsensitiveSearch].location != NSNotFound)) {
                    return v;
                }
            }
        }
    }
    AVSpeechSynthesisVoice* best = nil;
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
            best = v;
        }
    }

    if (best) return best;
    return [AVSpeechSynthesisVoice voiceWithLanguage:langTag];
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

} // namespace
} // namespace hoverdict

@interface HoverDictSpeechDelegate : NSObject <AVSpeechSynthesizerDelegate, AVAudioPlayerDelegate> {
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
            hoverdict::emitState(rt, gen, true);
        }
    }
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didFinishSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer;
    if (auto rt = _runtime.lock()) {
        uint64_t gen = [self generationForUtterance:utterance];
        hoverdict::emitState(rt, gen, false);
    }
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didCancelSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer;
    if (auto rt = _runtime.lock()) {
        uint64_t gen = [self generationForUtterance:utterance];
        hoverdict::emitState(rt, gen, false);
    }
}

- (void)audioPlayerDidFinishPlaying:(AVAudioPlayer*)player successfully:(BOOL)flag {
    (void)flag;
    if (auto rt = _runtime.lock()) {
        if (rt->cloudPlayer == player) {
            uint64_t gen = rt->cloudPlayerGen;
            rt->cloudPlayer = nil;
            rt->cloudPlayerGen = 0;
            hoverdict::emitState(rt, gen, false);
        }
    }
}

@end

namespace hoverdict {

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
    // Defer AVSpeechSynthesizer initialization until the first speakAsync() call so standby
    // never spawns macOS's MauiAUSP XPC helper or opens an idle audiomxd audio session.
}

void TtsEngine::stop() {
    std::shared_ptr<MacTtsRuntime> rt;
    {
        std::lock_guard<std::mutex> lock(mu_);
        running_ = false;
        pendingText_.clear();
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
        {
            std::lock_guard<std::mutex> lk(rt->cancelMu);
            if (rt->activeCloudCancel) rt->activeCloudCancel->store(true, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lk(rt->cbMu);
            rt->onState = nullptr;
        }
        auto cleanup = ^{
            if (rt->cloudPlayer) {
                [rt->cloudPlayer stop];
                rt->cloudPlayer.delegate = nil;
                rt->cloudPlayer = nil;
                rt->cloudPlayerGen = 0;
            }
            if (rt->synth) {
                if (rt->synth.isSpeaking || rt->synth.isPaused) {
                    [rt->synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
                }
                rt->synth.delegate = nil;
                rt->synth = nil;
            }
            rt->delegate = nil;
        };
        if ([NSThread isMainThread]) cleanup();
        else dispatch_async(dispatch_get_main_queue(), cleanup);
    }
}

void TtsEngine::updateConfig(const std::string& accent, const std::string& voiceHint) {
    std::lock_guard<std::mutex> lock(mu_);
    accent_ = accent.empty() ? "us" : accent;
    voiceHint_ = voiceHint;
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

uint64_t TtsEngine::speakAsync(const std::string& text, const std::string& langHint) {
    std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return 0;

    uint64_t gen = 0;
    std::string accent;
    std::string voiceHint;
    TtsCloudConfig cloudSnap;
    TtsLocalConfig localSnap;
    auto localRt = localRuntime_;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return 0;
        gen = ++pendingGen_;
        accent = accent_;
        voiceHint = voiceHint_;
        cloudSnap = cloudCfg_;
        localSnap = localCfg_;
    }

    auto rt = lookupRuntime(this);
    if (!rt) return 0;
    rt->latestGen.store(gen, std::memory_order_release);

    auto cloudCancel = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lk(rt->cancelMu);
        if (rt->activeCloudCancel) rt->activeCloudCancel->store(true, std::memory_order_release);
        rt->activeCloudCancel = cloudCancel;
    }

    std::string textCopy = std::move(trimmed);
    std::string langHintCopy = langHint;
    auto speakSystemOnMain = [rt, gen, textCopy, langHintCopy, accent, voiceHint]() {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!rt->alive.load(std::memory_order_acquire)) return;
            if (rt->latestGen.load(std::memory_order_acquire) != gen) {
                emitState(rt, gen, false);
                return;
            }

            @autoreleasepool {
                if (rt->cloudPlayer) {
                    [rt->cloudPlayer stop];
                    rt->cloudPlayer.delegate = nil;
                    rt->cloudPlayer = nil;
                    rt->cloudPlayerGen = 0;
                }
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
                utt.rate = AVSpeechUtteranceDefaultSpeechRate;
                utt.volume = 1.0f;
                const TtsLanguageInfo resolved = resolveTtsLanguage(textCopy, langHintCopy, accent);
                NSString* langTag = [NSString stringWithUTF8String:resolved.bcp47.c_str()];
                if (!langTag) langTag = detectLanguageTagForText(textCopy, accent);
                AVSpeechSynthesisVoice* voice = selectBestMacVoice(langTag, voiceHint);
                if (voice) utt.voice = voice;

                [rt->synth speakUtterance:utt];
            }
        });
    };

    auto playWavOnMain = [rt, gen, speakSystemOnMain](std::vector<uint8_t> wav) {
        auto wavPtr = std::make_shared<std::vector<uint8_t>>(std::move(wav));
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!rt->alive.load(std::memory_order_acquire)) return;
            if (rt->latestGen.load(std::memory_order_acquire) != gen) {
                emitState(rt, gen, false);
                return;
            }
            @autoreleasepool {
                if (rt->synth && (rt->synth.isSpeaking || rt->synth.isPaused)) {
                    [rt->synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
                }
                if (rt->cloudPlayer) {
                    [rt->cloudPlayer stop];
                    rt->cloudPlayer.delegate = nil;
                    rt->cloudPlayer = nil;
                }
                if (!rt->delegate) {
                    rt->delegate = [[HoverDictSpeechDelegate alloc] initWithRuntime:rt];
                }
                NSData* data = [NSData dataWithBytes:wavPtr->data() length:wavPtr->size()];
                NSError* err = nil;
                AVAudioPlayer* player = [[AVAudioPlayer alloc] initWithData:data error:&err];
                if (player && !err) {
                    player.delegate = rt->delegate;
                    rt->cloudPlayer = player;
                    rt->cloudPlayerGen = gen;
                    emitState(rt, gen, true);
                    if (![player play]) {
                        rt->cloudPlayer = nil;
                        rt->cloudPlayerGen = 0;
                        emitState(rt, gen, false);
                        speakSystemOnMain();
                    }
                } else {
                    speakSystemOnMain();
                }
            }
        });
    };

    if (cloudSnap.isUsable()) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (!rt->alive.load(std::memory_order_acquire)) return;
            if (rt->latestGen.load(std::memory_order_acquire) != gen) {
                emitState(rt, gen, false);
                return;
            }

            TtsStreamResult res = synthesizeCloudTtsStream(cloudSnap, textCopy, nullptr, cloudCancel.get(), "", langHintCopy);
            if (!rt->alive.load(std::memory_order_acquire)) return;
            if (rt->latestGen.load(std::memory_order_acquire) != gen || res.cancelled) {
                emitState(rt, gen, false);
                return;
            }

            if (res.ok && !res.fullPcm.empty()) {
                playWavOnMain(buildWavFromPcm16Mono(res.fullPcm.data(), res.fullPcm.size(), res.sampleRate));
                return;
            }
            logWarn("Cloud TTS failed on macOS (" + res.error + "); falling back to AVSpeechSynthesizer");
            speakSystemOnMain();
        });
        return gen;
    }

    if (localSnap.isUsable() && localRt) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (!rt->alive.load(std::memory_order_acquire)) return;
            if (rt->latestGen.load(std::memory_order_acquire) != gen) {
                emitState(rt, gen, false);
                return;
            }

            TtsStreamResult res = localRt->synthesizeStream(localSnap, textCopy, nullptr, cloudCancel.get(), "", langHintCopy);
            if (!rt->alive.load(std::memory_order_acquire)) return;
            if (rt->latestGen.load(std::memory_order_acquire) != gen || res.cancelled) {
                emitState(rt, gen, false);
                return;
            }

            if (res.ok && !res.fullPcm.empty()) {
                logInfo(std::string("Local TTS OK (") + localSnap.displayName +
                        (res.fromCache ? ", cache 0ms)" :
                            (", total=" + std::to_string(static_cast<int>(res.totalMs)) + "ms)")));
                playWavOnMain(buildWavFromPcm16Mono(res.fullPcm.data(), res.fullPcm.size(), res.sampleRate));
                return;
            }
            if (res.unsupportedLanguage) {
                logInfo("Local TTS (" + localSnap.displayName + ") skipped unsupported script; using AVSpeechSynthesizer");
            } else {
                logWarn("Local TTS failed on macOS (" + res.error + "); falling back to AVSpeechSynthesizer");
            }
            speakSystemOnMain();
        });
        return gen;
    }

    speakSystemOnMain();
    return gen;
}

void TtsEngine::cancelPlayback() {
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        pendingText_.clear();
        gen = ++pendingGen_;
    }
    auto rt = lookupRuntime(this);
    if (!rt) return;
    rt->latestGen.store(gen, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(rt->cancelMu);
        if (rt->activeCloudCancel) rt->activeCloudCancel->store(true, std::memory_order_release);
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!rt->alive.load(std::memory_order_acquire)) return;
        if (rt->cloudPlayer) {
            uint64_t pGen = rt->cloudPlayerGen;
            [rt->cloudPlayer stop];
            rt->cloudPlayer.delegate = nil;
            rt->cloudPlayer = nil;
            rt->cloudPlayerGen = 0;
            emitState(rt, pGen, false);
        }
        if (rt->synth && (rt->synth.isSpeaking || rt->synth.isPaused)) {
            [rt->synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
        }
    });
}

void TtsEngine::workerLoop() {
    // Unused on macOS: AVSpeechSynthesizer executes on the main RunLoop queue.
}

} // namespace hoverdict
