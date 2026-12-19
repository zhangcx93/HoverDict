#pragma once

#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>

namespace hoverdict {

enum class SpeakTarget {
    None,
    Word,
    Sentence,
    InlineWord
};

// Shared speaker playback state machine for PopupWindow and MainWindow.
// - Word speaker: clicking always speaks / re-speaks the word.
// - Sentence speaker: clicking while sentence playback/synthesis is active stops speaking;
//   otherwise starts speaking the contextual sentence.
// - Inline word click: clicking any hovered word/phrase inside the bilingual sentence box speaks it.
// - Monotonic TTS generation IDs ensure stale async end/start notifications from interrupted
//   or other-window utterances never corrupt the active target or trigger the wrong speaker icon.
struct SpeakerController {
    uint64_t activeGen = 0;
    SpeakTarget target = SpeakTarget::None;
    bool speaking = false;

    bool isWordPulsing() const {
        return speaking && target == SpeakTarget::Word;
    }

    bool isSentencePulsing() const {
        return speaking && target == SpeakTarget::Sentence;
    }

    bool isInlineWordPulsing() const {
        return speaking && target == SpeakTarget::InlineWord;
    }

    bool isSentenceActive() const {
        return activeGen != 0 && target == SpeakTarget::Sentence;
    }

    template <typename SpeakFn>
    static uint64_t invokeSpeak(SpeakFn&& speakFn, const std::string& text, const std::string& langHint) {
        if constexpr (std::is_invocable_v<SpeakFn, const std::string&, const std::string&>) {
            return speakFn(text, langHint);
        } else {
            return speakFn(text);
        }
    }

    template <typename SpeakFn>
    bool clickWord(const std::string& word, SpeakFn&& speakFn, const std::string& langHint = {}) {
        if (word.empty()) return false;
        const uint64_t gen = invokeSpeak(std::forward<SpeakFn>(speakFn), word, langHint);
        activeGen = gen;
        target = (gen != 0) ? SpeakTarget::Word : SpeakTarget::None;
        speaking = false;
        return gen != 0;
    }

    template <typename SpeakFn>
    bool clickInlineWord(const std::string& text, SpeakFn&& speakFn, const std::string& langHint = {}) {
        if (text.empty()) return false;
        const uint64_t gen = invokeSpeak(std::forward<SpeakFn>(speakFn), text, langHint);
        activeGen = gen;
        target = (gen != 0) ? SpeakTarget::InlineWord : SpeakTarget::None;
        speaking = false;
        return gen != 0;
    }

    template <typename SpeakFn, typename StopFn>
    bool clickSentence(const std::string& sentence, SpeakFn&& speakFn, StopFn&& stopFn,
                       const std::string& langHint = {}) {
        if (isSentenceActive()) {
            reset();
            stopFn();
            return false;
        }
        if (sentence.empty()) return false;
        const uint64_t gen = invokeSpeak(std::forward<SpeakFn>(speakFn), sentence, langHint);
        activeGen = gen;
        target = (gen != 0) ? SpeakTarget::Sentence : SpeakTarget::None;
        speaking = false;
        return gen != 0;
    }

    bool onTtsState(uint64_t gen, bool isSpeaking) {
        if (gen == 0 || gen != activeGen) return false;
        if (isSpeaking) {
            if (speaking) return false;
            speaking = true;
            return true;
        }
        reset();
        return true;
    }

    void reset() {
        activeGen = 0;
        target = SpeakTarget::None;
        speaking = false;
    }
};

} // namespace hoverdict
