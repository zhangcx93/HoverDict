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
    uint64_t sourceUpdatedAtMs = 0; // Stage-1 ASR timestamp (never mutated by Stage-2 async translation callbacks)
    bool sourceFinalized = false;   // True once Stage-1 ASR has sealed `original`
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
    std::string stablePrefix = {};
    std::string fullText = {};
    bool isFinal = false;
    bool hasNativeTranslation = false;
    std::string nativeTranslation = {}; // Populated directly by native simultaneous-translate adapters (e.g. gemini-4-live-translate)
    bool atomicTurnRow = false;    // Keep 1 API turn = 1 subtitle row (never split speculative punctuation mid-turn)
    std::string detectedLanguageCode = {}; // Native BCP-47 language code reported by ASR API (e.g. "zh", "en")
    bool speakerPaused = false;    // Pure acoustic VAD breath/clause pause -> translate settled tail immediately without severing turn
    bool retractOpenTurn = false;  // Authoritative empty/non-speech ASR final -> retract & discard speculative open turn
};

enum class CaptionErrorKind : uint8_t {
    None = 0,
    Overloaded,     // HTTP 503/502/504 / model busy / high demand
    RateLimited,    // HTTP 429 / rate limit / quota exceeded
    AuthOrBilling,  // HTTP 401/402/403 / API key / billing / credits
    ModelNotFound,  // HTTP 404 / model not found / unsupported
    NetworkTimeout, // Timed out / connection failed / network unreachable
    Unconfigured,   // No speech or AI model configured
    General         // Other ASR / translation / audio errors
};

inline CaptionErrorKind classifyCaptionError(const std::string& rawError, bool isUnconfigured = false) {
    if (isUnconfigured) return CaptionErrorKind::Unconfigured;
    const std::string lo = toLowerAscii(trimAscii(rawError));
    if (lo.empty()) return CaptionErrorKind::None;
    if (lo.find("503") != std::string::npos || lo.find("502") != std::string::npos ||
        lo.find("504") != std::string::npos || lo.find("overload") != std::string::npos ||
        lo.find("high demand") != std::string::npos || lo.find("busy") != std::string::npos ||
        lo.find("service unavailable") != std::string::npos ||
        lo.find("temporarily unavailable") != std::string::npos ||
        lo.find("capacity") != std::string::npos) {
        return CaptionErrorKind::Overloaded;
    }
    if (lo.find("429") != std::string::npos || lo.find("rate limit") != std::string::npos ||
        lo.find("too many requests") != std::string::npos || lo.find("quota") != std::string::npos ||
        lo.find("resource_exhausted") != std::string::npos ||
        lo.find("resource exhausted") != std::string::npos) {
        return CaptionErrorKind::RateLimited;
    }
    if (lo.find("401") != std::string::npos || lo.find("402") != std::string::npos ||
        lo.find("403") != std::string::npos || lo.find("api key") != std::string::npos ||
        lo.find("unauthorized") != std::string::npos || lo.find("forbidden") != std::string::npos ||
        lo.find("billing") != std::string::npos || lo.find("credit") != std::string::npos ||
        lo.find("insufficient") != std::string::npos || lo.find("permission") != std::string::npos) {
        return CaptionErrorKind::AuthOrBilling;
    }
    if (lo.find("404") != std::string::npos || lo.find("model_not_found") != std::string::npos ||
        lo.find("not found") != std::string::npos || lo.find("does not exist") != std::string::npos ||
        lo.find("unknown model") != std::string::npos || lo.find("invalid model") != std::string::npos) {
        return CaptionErrorKind::ModelNotFound;
    }
    if (lo.find("timed out") != std::string::npos || lo.find("timeout") != std::string::npos ||
        lo.find("connect") != std::string::npos || lo.find("network") != std::string::npos ||
        lo.find("dns") != std::string::npos || lo.find("resolve") != std::string::npos ||
        lo.find("unreachable") != std::string::npos || lo.find("socket") != std::string::npos) {
        return CaptionErrorKind::NetworkTimeout;
    }
    return CaptionErrorKind::General;
}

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
    std::string errorMessage;   // Active error surfaced cleanly even when segments exist
    CaptionErrorKind errorKind = CaptionErrorKind::None;
    bool errorIsTranslation = false; // True when Stage-2 translation failed while ASR may stay live
    std::string providerBadge;
    uint64_t lastSpeechMs = 0;
    std::vector<CaptionSegment> segments;
};

// Tracks Stage-1 (ASR/capture/route) and Stage-2 (translation) errors independently so healthy
// ASR turns never clobber a translation 503 error, recovery clears it automatically, and
// dismissing an error suppresses repeated alerts of the same kind until recovery/retry/config change.
struct CaptionErrorState {
    std::string asrError;
    bool asrUnconfigured = false;
    std::string translationError;
    std::string suppressedKey;
    uint32_t transientSpecTimeouts = 0;

    bool recordAsr(const std::string& err, bool isUnconfigured = false);
    bool recordTranslation(const std::string& err, bool isFinalJob = true);
    bool clearAsr();
    bool clearTranslation();
    void clearAll();
    bool dismissActive(CaptionDisplayMode mode);
    void applyToSnapshot(CaptionViewSnapshot& snap, const std::string& defaultListeningStatus) const;
};

} // namespace hoverdict
