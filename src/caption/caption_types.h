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
    bool sameLanguage = false;     // Confirmed already in target language (no translation line needed)
    uint64_t createdAtMs = 0;      // Speech onset timestamp
    uint64_t transRevision = 0;    // Applied LLM job ID
    uint64_t sourceUpdatedAtMs = 0;// Stage-1 ASR timestamp (never mutated by Stage-2 async callbacks)
    bool sourceFinalized = false;  // True once Stage-1 ASR has sealed `original`
    bool mergedFromPrev = false;   // True once a subsequent pause-split turn folded into this row
    bool splitTail = false;        // True when spawned as a child of an intra-turn split
    bool asrProvenSame = false;    // True when `sameLanguage` came directly from structured ASR metadata
    uint64_t splitFromId = 0;      // Parent piece ID if spawned by split (0 otherwise)
    std::vector<uint64_t> mergedFromIds; // Absorbed neighbor piece IDs folded into this piece

    bool empty() const { return original.empty() && translation.empty(); }
};

struct CaptionCommittedLine {
    std::string orig;
    std::string trans;
};

// Canonical turn-level update emitted by Stage-1 speech adapters
// (Local Qwen3-ASR/Whisper, Gemini Live, OpenAI Realtime, DashScope Fun-ASR / LiveTranslate).
struct CaptionTurnUpdate {
    uint64_t turnId = 0;
    std::string stablePrefix = {};
    std::string fullText = {};
    bool isFinal = false;
    bool hasNativeTranslation = false;
    std::string nativeTranslation = {};
    bool atomicTurnRow = false;
    std::string detectedLanguageCode = {};
    bool speakerPaused = false;
    bool retractOpenTurn = false;
    bool hasDualTrackFinality = false;
    bool inputFinalized = false;
    bool outputFinalized = false;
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
        lo.find("unreachable") != std::string::npos || lo.find("socket") != std::string::npos ||
        lo.find("resend") != std::string::npos || lo.find("error 12032") != std::string::npos ||
        lo.find("receive failed") != std::string::npos || lo.find("send failed") != std::string::npos ||
        lo.find("write failed") != std::string::npos || lo.find("querydata failed") != std::string::npos ||
        lo.find("readdata failed") != std::string::npos || lo.find("tls/ssl") != std::string::npos ||
        lo.find("reset by peer") != std::string::npos || lo.find("broken pipe") != std::string::npos) {
        return CaptionErrorKind::NetworkTimeout;
    }
    return CaptionErrorKind::General;
}

struct CaptionViewSnapshot {
    uint64_t epoch = 1;
    uint64_t version = 0;
    bool active = false;
    bool paused = false;
    bool warmingUp = false;
    bool hearingSpeech = false;
    bool transcribing = false;
    AudioCaptureSource source = AudioCaptureSource::System;
    CaptionDisplayMode displayMode = CaptionDisplayMode::Bilingual;
    float meterLevel = 0.0f;
    std::string statusText;
    bool isErrorStatus = false;
    std::string errorMessage;
    CaptionErrorKind errorKind = CaptionErrorKind::None;
    bool errorIsTranslation = false;
    std::string providerBadge;
    uint64_t lastSpeechMs = 0;
    std::vector<CaptionSegment> segments;
};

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
