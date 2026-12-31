#pragma once

#include "ai/ai_chat_transport.h"

namespace hoverdict::ai_detail {

// Highlight & Unicode text matching primitives (highlight_matcher.cpp)
void trimHighlightSpanBounds(const std::string& s, size_t& start, size_t& end);
std::string trimHighlightText(const std::string& s);
bool isSingleCjkIdeographUtf8(const std::string& s);
bool isLemmaOfToken(const std::string& candidateBase, const std::string& surfaceToken);
bool tokenHasCjkOrKana(const std::string& s);
bool tokenHasUnspacedScript(const std::string& s);
bool isFlexibleSeparatorCp(uint32_t cp);
size_t countWordTokens(const std::string& s);
size_t countMeaningfulCps(const std::string& s);

bool findWordSpanUnicode(const std::string& haystack,
                         const std::string& needle,
                         bool wholeWord,
                         size_t& outStart,
                         size_t& outLen,
                         double preferredRelPos = -1.0);
bool containsWholeWordUnicode(const std::string& sentence, const std::string& word);
bool findFlexibleSpanInText(const std::string& haystack,
                            const std::string& needle,
                            double preferredRelPos,
                            TextSpan& outSpan);
std::vector<TextSpan> findAllFlexibleSpans(const std::string& haystack,
                                           const std::string& needle);
std::string wrapWordWithBrackets(const std::string& sentence,
                                 const std::string& word,
                                 double preferredRelPos = -1.0);

// Highlight reconciliation & alignment helpers (highlight_reconcile.cpp / word_alignment.cpp)
std::string stripLeadingPosPrefix(std::string s, bool knownPosOnly = false);
std::string buildCompactNormalizedKey(const std::string& s, bool stripMod = false);
bool isBareSingleWordEcho(const std::string& plainSent, const std::string& targetWord);
bool isSentenceGroundedToHoveredLine(const OcrHit& ocrHit,
                                     const HighlightedText& candidateSentence,
                                     const std::string& targetWord);
void reconcileTranslationHighlight(HighlightedText& trans,
                                   const std::string& hlField,
                                   const std::string& contextMeaning,
                                   const std::string& sourceWord,
                                   double srcRelPos);
std::string findAlignedTargetHintForWord(
    const HighlightedText& sentence,
    const std::string& targetWord,
    const std::vector<std::pair<std::string, std::string>>& rawPairs);

std::string cleanAlignmentPiece(const std::string& raw);
bool isWholeSentenceBloated(const std::string& fullText, const TextSpan& sp);
bool isSpanClaimed(const std::vector<uint8_t>& claimed, const TextSpan& sp);
void markSpanClaimed(std::vector<uint8_t>& claimed, const TextSpan& sp);
bool gapIsOnlySpace(const std::string& text, size_t aEnd, size_t bStart);
void sortAlignmentsBySourceStart(std::vector<WordAlignment>& alignments);
std::vector<WordAlignment> mergeAlignmentLists(const std::string& sentenceText,
                                               const std::string& translationText,
                                               std::vector<WordAlignment> primary,
                                               const std::vector<WordAlignment>& secondary);

// Endpoint capability cache & Ollama /api/show probing (ai_endpoint_caps.cpp)
struct EndpointCapFlags {
    bool omitReasoningEffort = false;
    bool geminiPreferLowThinking = false;
    bool omitJsonSchema = false;
    bool omitResponseFormat = false;
    bool omitMediaResolution = false;
    bool omitVision = false;
    bool fallbackToOpenAi = false;
    bool ollamaShowProbed = false;
    bool ollamaSupportsThinking = false;
    bool ollamaSupportsAudio = false;
    uint64_t ollamaShowRetryAfterMs = 0;
};

struct OllamaShowResult {
    bool ok = false;
    int statusCode = 0;
    std::string rawBody;
    bool hasCapabilities = false;
    bool hasVision = false;
    bool hasThinking = false;
    bool hasAudio = false;
    bool hasProjector = false;
};

bool isOpenAiReasoningModel(const std::string& lowMd);
std::string makeEndpointCapKey(const std::string& endpoint, const std::string& model);
EndpointCapFlags getEndpointCapFlags(const std::string& key);
void updateEndpointCapFlags(const std::string& key, const std::function<void(EndpointCapFlags&)>& mutator);
OllamaShowResult queryOllamaShow(const std::string& baseUrl,
                                 const std::string& model,
                                 const std::string& apiKey,
                                 int timeoutMs,
                                 const std::atomic<bool>* cancelFlag);

// Provider payload builders & response parsers (ai_connectors.cpp)
JsonValue buildGeminiNativePayload(const ChatCallRequest& req,
                                   bool omitThinking = false,
                                   bool omitMediaRes = false,
                                   bool omitSchema = false,
                                   int minMaxTokens = 0,
                                   bool preferLowThinking = false);
JsonValue buildOpenAiCompatiblePayload(const ChatCallRequest& req,
                                       CloudConnectorKind kind,
                                       bool omitReasoning = false,
                                       bool omitJsonSchema = false,
                                       bool omitResponseFormat = false,
                                       const char* forceReasoningEffort = nullptr,
                                       int minMaxTokens = 0);
JsonValue buildOllamaNativePayload(const ChatCallRequest& req,
                                   bool stream,
                                   bool includeThink = false,
                                   const char* thinkLevel = nullptr,
                                   bool omitJsonSchema = false,
                                   bool omitResponseFormat = false,
                                   int minNumPredict = 0);
bool parseGeminiNativeResponse(const std::string& body,
                               std::string& outText,
                               std::string& outUsage,
                               std::string& outErr,
                               bool* outThinkingConsumed = nullptr,
                               bool* outTruncated = nullptr,
                               std::string* outFinishReason = nullptr);
bool parseOpenAiChatResponse(const std::string& body,
                             std::string& outText,
                             std::string& outUsage,
                             std::string& outErr,
                             bool* outThinkingConsumed = nullptr,
                             bool* outTruncated = nullptr,
                             std::string* outFinishReason = nullptr);
bool parseOllamaNativeResponse(const std::string& body,
                               std::string& outText,
                               std::string& outUsage,
                               std::string& outErr,
                               bool* outThinkingConsumed = nullptr,
                               bool* outTruncated = nullptr,
                               std::string* outFinishReason = nullptr);

// Adaptive TTFB hedging (ai_hedge.cpp)
struct HedgeCallParams {
    std::string targetUrl;
    std::string bodyStr;
    std::string bearerTok;
    std::string extraHdrs;
    std::string capKey;
    bool isLocal = false;
    bool hasImage = false;
    bool hasAudio = false;
    bool isSlowReasoning = false;
    uint64_t overallDeadline = 0;
    const std::atomic<bool>* cancelFlag = nullptr;
};

struct HedgedStreamResult {
    HttpResponse resp;
    std::string accumulated;
    std::string usageSummary;
    std::string streamErr;
    std::string finishReason;
    bool truncated = false;
    bool emittedAny = false;
};

HttpResponse runHedgedPostRequest(const HedgeCallParams& params);
HedgedStreamResult runHedgedStreamRequest(const HedgeCallParams& params,
                                          CloudConnectorKind kind,
                                          const std::function<void(const std::string&)>& onDelta);

// LLM TOON protocol & prompt helpers (ai_protocol.cpp / ai_stream_toon.cpp / ai_prompts.cpp)
double computeOcrWordRelPos(const OcrHit& hit);
double computeHighlightRelPos(const HighlightedText& sent, double fallbackRelPos);

enum class LlmToonParseStatus {
    Ok = 0,
    OkSalvaged,     // Recovered valid core fields from a truncated / tail-corrupted TOON document
    EmptyResponse,  // Valid TOON object where the model intentionally reported no word/content
    InvalidToon     // Could not decode usable TOON object
};

LlmToonParseStatus parseAiExplainToonDetailed(const std::string& rawLlm,
                                              const OcrHit& ocrHit,
                                              AiExplainResult& out,
                                              std::string* outDiagError = nullptr,
                                              size_t* outRawAlignCount = nullptr);
bool tryExtractPartialStreamingHoverToon(const std::string& accumulatedToon,
                                         const std::string& fallbackWord,
                                         AiExplainResult& outPartial);
struct FastTranslateStreamState {
    std::string contextMeaning;
    bool hasInSentence = false;
    bool inSentence = true;
    HighlightedText cleanedSentence;
    HighlightedText partialTranslation;
};
bool tryExtractStreamingFastTranslateProgress(const std::string& accumulatedToon,
                                              const std::string& targetWord,
                                              FastTranslateStreamState& outState);
bool tryExtractStreamingFastTranslateProgress(const std::string& accumulatedToon,
                                              std::string& outContextMeaning,
                                              HighlightedText& outPartialTranslation);
bool tryExtractPartialFastTranslateToon(const std::string& accumulatedToon,
                                        std::string& outContextMeaning);

std::string buildPromptExamplesForHover(const std::string& targetLang, bool includeAlignments = true);
std::string buildPromptExampleToon(const std::string& targetLang);
std::string buildLocalHoverSystemPrompt(const std::string& targetLang,
                                        bool hasImage,
                                        const std::string& sourceHintLine,
                                        bool enableTypoCheck = false,
                                        bool showPhoneticInExample = false);
bool isLowercaseMatchedOnlyByAllCapsAcronym(const std::string& surfaceWord,
                                            const DictEntry& dict);
bool isDigitCorruptedOcrToken(const std::string& rawToken, const std::string& cleanWord);
bool shouldEnableTypoPrompt(const DictEntry* initialDict, const std::string& word,
                            const std::string& rawToken = "",
                            const std::string& sentenceContext = "");
std::string buildSentenceCleanupPromptRule(bool hasImage);
std::string buildAlignmentPromptRule(bool withInSentence);
std::string buildDictGapPromptRule(const std::string& targetLang);
std::string formatDictGapHintForPrompt(const DictEntry* initialDict, const std::string& word,
                                       bool ocrLowConfidence = false,
                                       bool isStandaloneSearch = false,
                                       const std::string& rawToken = "");
std::string sanitizeAiDictDef(const std::string& rawDef);
std::string buildMarkedOcrExcerptBlock(const OcrHit& ocrHit, double ocrRelPos);
std::string buildSourceHintLine(const AppConfig& cfg);
std::string buildVisionUserPrompt(const std::string& lead,
                                  const std::string& visionScreenContextBlock,
                                  const OcrHit& ocrHit,
                                  bool ocrHasSafeSentence,
                                  const std::string& dictGapHint,
                                  bool includeOcrTextHints = true);
std::string buildVisionStage1SystemPrompt(const std::string& targetLang,
                                          const std::string& sourceHintLine,
                                          const std::string& dictGapRule);
std::string buildCloudHoverSystemPrompt(const std::string& targetLang,
                                        bool hasImage,
                                        const std::string& sourceHintLine,
                                        const std::string& dictGapRule,
                                        const std::string& hoverExamples,
                                        bool includeAlignments = true,
                                        bool compactHelium = false);
std::string buildStandaloneContextSystemPrompt(const std::string& targetLang,
                                               const std::string& dictGapRule,
                                               const std::string& hoverExamples);
std::string buildSplitTranslatorSystemPrompt(const std::string& targetLang,
                                             const std::string& dictGapRule,
                                             const std::string& exampleToon);
std::string buildDedicatedMtSentencePrompt(const std::string& targetLang,
                                           const std::string& markedSrc);
void buildTextLookupPrompts(bool isCloud,
                            bool looksLikeSentence,
                            const std::string& targetLang,
                            const std::string& altLang,
                            const std::string& effectiveDest,
                            const std::string& trimmed,
                            const DictEntry* initialDict,
                            std::string& outSys,
                            std::string& outUser);
void buildLeanHoverTranslatePrompts(const std::string& targetLang,
                                    bool useCompactHelium,
                                    const std::string& word,
                                    const std::string& markedSentence,
                                    const ScreenContext* screenCtx,
                                    std::string& outSys,
                                    std::string& outUser);
const std::string& getAlignSystemPrompt();
void buildParagraphPrompts(bool asVision,
                           bool useDedicatedMt,
                           const AppConfig& cfg,
                           const std::string& targetLang,
                           const std::string& altLang,
                           const std::string& trimmedOcr,
                           const std::string& ctxMeta,
                           std::string& outSys,
                           std::string& outUser);
bool inputLooksLikeSentence(const std::string& trimmed);
std::string pickAlternateTargetForSameLangInput(const AppConfig& cfg, const std::string& targetLang);
bool inputProbablyMatchesTargetLang(const std::string& text, const std::string& targetLang);
bool textLeaksSourceScriptInsteadOfTarget(const std::string& text, const std::string& targetLang);
bool isTranslationRawSourceEcho(const std::string& sourcePlain,
                                const std::string& translationPlain,
                                const std::string& targetLang);
bool isConfidentInstalledScriptProse(const OcrHit& hit);

} // namespace hoverdict::ai_detail
