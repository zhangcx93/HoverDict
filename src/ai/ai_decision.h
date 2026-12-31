#pragma once

#include "common/types.h"
#include "ocr/cjk_glyph_matcher.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

struct SenseCandidate {
    std::string id;    // Stable key passed to Decisions API ("s0", "s1", ...)
    std::string pos;   // Optional POS tag ("n.", "v.", "adj.")
    std::string gloss; // Concise definition clause in target language
};

struct HoverDecisionInput {
    std::string word;
    std::string sentence;
    std::string targetLanguage;
    bool hasSentenceContext = false;
    const ScreenContext* screenCtx = nullptr;
    std::vector<std::string> nearbyUiTexts;
    const std::vector<uint8_t>* jpegImage = nullptr;
    std::vector<SenseCandidate> senses;
};

struct HoverDecisionResult {
    bool ok = false;
    std::string error;
    double elapsedMs = 0.0;
    int inputTokens = 0;

    int chosenSenseIndex = -1;
    double senseConfidence = 0.0;

    bool hasInSentence = false;
    bool inSentence = false;
    double inSentenceProb = 0.5;

    bool hasAlreadyTargetLang = false;
    bool alreadyTargetLang = false;
    double alreadyTargetProb = 0.0;

    bool hasOcrMatchesPixels = false;
    bool ocrMatchesPixels = true;
    double ocrMatchesProb = 1.0;
};

// Returns true when `endpoint` + `model` should use Gemini's native POST /v1beta/decisions endpoint
// (zero output tokens, calibrated probabilities across parallel choice/noul questions).
bool isGeminiDecisionsTarget(const std::string& endpoint, const std::string& model);

// Builds https://<origin>/v1beta/decisions from any Gemini endpoint URL.
std::string buildGeminiDecisionsUrl(const std::string& endpoint);

// Returns true when `endpoint` + `model` targets Bailian's dedicated `decision-model`
// (`POST https://{workspace}.{region}.maas.aliyuncs.com/compatible-mode/v1/systemone`).
bool isBailianDecisionsTarget(const std::string& endpoint, const std::string& model);
std::string buildBailianDecisionsUrl(const std::string& endpoint);
std::string buildBailianHoverDecisionPayloadJson(const std::string& model,
                                                 const HoverDecisionInput& in);
bool parseBailianLogprobsDecisionResponse(const std::string& body,
                                          size_t senseCount,
                                          bool expectOcrToken,
                                          HoverDecisionResult& out);

// Extracts up to `maxCount` distinct concise sense candidates from an offline dictionary entry
// so fast classifiers (like gemini-decision-2) can disambiguate polysemous words accurately.
std::vector<SenseCandidate> extractSenseCandidatesFromDict(const DictEntry& entry,
                                                           const std::string& targetLanguage,
                                                           size_t maxCount = 10);

// Formats a selected offline sense cleanly for display as `contextMeaning`.
std::string formatChosenSenseMeaning(const SenseCandidate& sense);

// Pure JSON builder & parser exposed for deterministic unit testing.
std::string buildGeminiHoverDecisionPayloadJson(const std::string& model,
                                                const HoverDecisionInput& in);
bool parseGeminiHoverDecisionResponse(const std::string& body,
                                      size_t senseCount,
                                      HoverDecisionResult& out);

// Executes a fast hover classification & sense-disambiguation call.
// Uses native POST /v1beta/decisions for Gemini Decision models, and falls back cleanly
// to a compact structured JSON call for generic OpenAI-compatible classifier models.
HoverDecisionResult runHoverDecision(const std::string& endpoint,
                                     const std::string& model,
                                     const std::string& apiKey,
                                     const HoverDecisionInput& in,
                                     int timeoutMs,
                                     const std::atomic<bool>* cancelFlag = nullptr);

// Quick connectivity check for Settings "Test Connection" when a Decision model is configured.
bool testDecisionConnection(const std::string& endpoint,
                            const std::string& model,
                            const std::string& apiKey,
                            std::string& outMessage,
                            const std::atomic<bool>* cancelFlag = nullptr,
                            int timeoutMs = 8000);

} // namespace hoverdict
