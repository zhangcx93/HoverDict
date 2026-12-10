#include "audio/tts_engine.h"
#include "common/utf8.h"

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>

@interface HoverDictSpeechDelegate : NSObject <AVSpeechSynthesizerDelegate>
@property (nonatomic, assign) std::function<void(uint64_t, bool)>* callback;
@property (nonatomic, assign) uint64_t activeGen;
@end

@implementation HoverDictSpeechDelegate
- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didStartSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer; (void)utterance;
    if (self.callback && *self.callback && self.activeGen != 0) {
        (*self.callback)(self.activeGen, true);
    }
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didFinishSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer; (void)utterance;
    if (self.callback && *self.callback && self.activeGen != 0) {
        (*self.callback)(self.activeGen, false);
    }
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didCancelSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer; (void)utterance;
    if (self.callback && *self.callback && self.activeGen != 0) {
        (*self.callback)(self.activeGen, false);
    }
}
@end

namespace hoverdict {

TtsEngine::TtsEngine() = default;
TtsEngine::~TtsEngine() { stop(); }

void TtsEngine::start(StateCallback onStateChanged) {
    stop();
    std::lock_guard<std::mutex> lock(mu_);
    onState_ = std::move(onStateChanged);
    running_ = true;
    worker_ = std::thread([this]() { workerLoop(); });
}

void TtsEngine::stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return;
        running_ = false;
        pendingText_.clear();
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void TtsEngine::updateConfig(const std::string& accent, const std::string& voiceHint) {
    std::lock_guard<std::mutex> lock(mu_);
    accent_ = accent.empty() ? "us" : accent;
    voiceHint_ = voiceHint;
}

uint64_t TtsEngine::speakAsync(const std::string& text) {
    std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return 0;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return 0;
        pendingText_ = std::move(trimmed);
        gen = ++pendingGen_;
    }
    cv_.notify_one();
    return gen;
}

void TtsEngine::cancelPlayback() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        pendingText_.clear();
        ++pendingGen_;
    }
    cv_.notify_one();
}

void TtsEngine::workerLoop() {
    @autoreleasepool {
        AVSpeechSynthesizer* synth = [[AVSpeechSynthesizer alloc] init];
        HoverDictSpeechDelegate* delegate = [[HoverDictSpeechDelegate alloc] init];
        delegate.callback = &onState_;
        synth.delegate = delegate;

        while (true) {
            std::string text;
            uint64_t gen = 0;
            std::string accent;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this, &gen]() {
                    return !running_ || pendingGen_ != gen;
                });
                if (!running_) break;
                gen = pendingGen_;
                text = pendingText_;
                accent = accent_;
                pendingText_.clear();
            }

            [synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
            if (text.empty()) continue;

            @autoreleasepool {
                NSString* nsText = [NSString stringWithUTF8String:text.c_str()];
                if (!nsText) continue;
                AVSpeechUtterance* utt = [AVSpeechUtterance speechUtteranceWithString:nsText];
                NSString* lang = (toLowerAscii(accent) == "uk") ? @"en-GB" : @"en-US";
                if (isCjkDominantUtf8(text)) lang = @"zh-CN";
                utt.voice = [AVSpeechSynthesisVoice voiceWithLanguage:lang];
                delegate.activeGen = gen;
                [synth speakUtterance:utt];
            }
        }
        [synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
        synth.delegate = nil;
    }
}

} // namespace hoverdict
