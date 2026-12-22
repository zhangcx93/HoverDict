#pragma once

#include "audio/audio_capture.h"
#include "common/utf8.h"

#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

enum class CaptionDisplayMode : uint8_t {
    OriginalOnly = 0,
    TranslationOnly = 1,
    Bilingual = 2
};

inline CaptionDisplayMode parseCaptionDisplayMode(const std::string& raw) {
    const std::string s = toLowerAscii(trimAscii(raw));
    if (s == "orig" || s == "original" || s == "subtitle") return CaptionDisplayMode::OriginalOnly;
    if (s == "trans" || s == "translation") return CaptionDisplayMode::TranslationOnly;
    return CaptionDisplayMode::Bilingual;
}

inline const char* captionDisplayModeToString(CaptionDisplayMode m) {
    switch (m) {
        case CaptionDisplayMode::OriginalOnly:    return "orig";
        case CaptionDisplayMode::TranslationOnly: return "trans";
        case CaptionDisplayMode::Bilingual:
        default:                                  return "bilingual";
    }
}

struct CaptionSegment {
    uint64_t id = 0;
    std::string original;
    std::string translation;
    bool streaming = false;
    bool isContinuation = false;
    uint64_t updatedAtMs = 0;
    bool sameLanguage = false; // True only when confirmed already in target language (no translation needed)
    uint64_t createdAtMs = 0;  // Creation timestamp for measuring inter-turn pause gaps independent of turn duration
    uint64_t transRevision = 0; // Monotonic translation revision (guards against out-of-order async callbacks)
    bool mergedFromPrev = false; // True once a subsequent pause-split turn has been folded into this row
    bool splitTail = false;      // True when spawned as the live tail of an intra-turn semantic split

    bool empty() const { return original.empty() && translation.empty(); }
};

// Canonical turn-level update emitted by every distinct speech model adapter
// (Local Qwen3-ASR, Gemini Live, OpenAI Realtime).
// The adapter explicitly owns `turnId` and `isFinal`; `stablePrefix` marks any leading text
// natively guaranteed immutable by the model (e.g. Qwen3-ASR assistant-prefilled prefix).
struct CaptionCommittedLine {
    std::string orig;
    std::string trans;
};

struct CaptionTurnUpdate {
    uint64_t turnId = 0;
    std::string stablePrefix;
    std::string fullText;
    bool isFinal = false;
    bool hasNativeTranslation = false;
    std::string nativeTranslation; // Populated directly by native simultaneous-translate adapters (e.g. gemini-4-live-translate)
    bool atomicTurnRow = false;    // Keep 1 API turn = 1 subtitle row (never split speculative punctuation mid-turn)
    std::string detectedLanguageCode; // Native BCP-47 language code reported by ASR API (e.g. "zh", "en")
    bool speakerPaused = false;    // Pure acoustic VAD breath/clause pause -> translate settled tail immediately without severing turn
};

struct CaptionViewSnapshot {
    bool active = false;
    bool paused = false;
    bool warmingUp = false;
    bool hearingSpeech = false; // Instant (<30ms) speech-detected indicator
    bool transcribing = false;  // Active ASR or translation indicator
    AudioCaptureSource source = AudioCaptureSource::System;
    CaptionDisplayMode displayMode = CaptionDisplayMode::Bilingual;
    float meterLevel = 0.0f;
    std::string statusText;     // Non-empty when warming up, paused, idle hint, or error
    bool isErrorStatus = false;
    std::string providerBadge;
    uint64_t lastSpeechMs = 0;
    std::vector<CaptionSegment> segments;
};

} // namespace hoverdict
