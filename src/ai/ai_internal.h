#pragma once

#include "ai/ai_client.h"
#include "ai/http_client.h"
#include "common/json_lite.h"
#include "common/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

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
std::string stripTrailingCjkModifier(const std::string& s);
std::string stripLeadingPosPrefix(std::string s, bool knownPosOnly = false);
std::string buildCompactNormalizedKey(const std::string& s, bool stripCjkMod = true);
bool isBareSingleWordEcho(const std::string& plainSent, const std::string& targetWord);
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
bool isEnglishDictSkipStopword(const std::string& low);
bool isCjkSingleParticle(const std::string& s);
void sortAlignmentsBySourceStart(std::vector<WordAlignment>& alignments);
std::vector<WordAlignment> mergeAlignmentLists(const std::string& sentenceText,
                                               const std::string& translationText,
                                               std::vector<WordAlignment> primary,
                                               const std::vector<WordAlignment>& secondary);

// Cloud & local connector protocol & schema selection (ai_connectors.cpp)
enum class CloudConnectorKind {
    GenericOpenAi = 0,
    GeminiNative  = 1,
    OpenAiNative  = 2,
    DeepSeek      = 3,
    OllamaNative  = 4
};

enum class AiJsonSchemaKind {
    None = 0,
    GenericJson,
    HoverExplain,
    HoverExplainFast,
    FastHoverTranslate,
    VisionStage1,
    WordExplain,
    SentenceTranslate,
    WordAlign,
    Ping
};

struct ChatCallRequest {
    std::string endpoint;
    std::string model;
    std::string apiKey;
    std::string systemPrompt;
    std::string userText;
    const std::vector<uint8_t>* jpegImage = nullptr;
    int maxTokens = 512;
    int timeoutMs = 20000;
    const std::atomic<bool>* cancelFlag = nullptr;
    AiJsonSchemaKind schema = AiJsonSchemaKind::HoverExplain;
    const char* imageDetail = nullptr;
    bool allowLocalTransientRetry = false;
    const std::vector<uint8_t>* audioBytes = nullptr;
    const char* audioMimeType = nullptr;
    const char* audioFormatTag = nullptr;
};

struct ChatCallResponse {
    bool ok = false;
    bool visionRejected = false;
    bool truncated = false;
    std::string finishReason;
    std::string assistantText;
    std::string error;
    std::string usageSummary;
};

struct ParsedEndpointUrl {
    std::string hostLower;
    int port = 0;
    std::string pathLower;
    std::string origin;
    bool isHttps = false;
};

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
    uint64_t ollamaShowRetryAfterMs = 0;
};

bool isNonCapability4xxErrorBody(const std::string& lowBody);
bool isFatalSameEndpointError(const std::string& errText);

struct OllamaShowResult {
    bool ok = false;
    int statusCode = 0;
    std::string rawBody;
    bool hasCapabilities = false;
    bool hasVision = false;
    bool hasThinking = false;
    bool hasProjector = false;
};

ParsedEndpointUrl parseEndpointUrl(const std::string& endpoint);
std::string normalizeEndpointUrl(const std::string& endpoint);
std::string extractEndpointBaseForApi(const std::string& endpoint);
bool isLocalEndpointUrl(const std::string& endpoint);
std::string normalizeOpenAiChatUrl(const std::string& endpoint);
std::string buildOllamaNativeUrl(const std::string& endpoint);
void registerConfirmedOllamaEndpoint(const std::string& endpoint);
void resetEndpointCapCacheForTests();
void resetAdaptiveHedgeStateForTests();

std::string makeEndpointCapKey(const std::string& endpoint, const std::string& model);
EndpointCapFlags getEndpointCapFlags(const std::string& key);
void updateEndpointCapFlags(const std::string& key, const std::function<void(EndpointCapFlags&)>& mutator);
OllamaShowResult queryOllamaShow(const std::string& baseUrl,
                                 const std::string& model,
                                 const std::string& apiKey,
                                 int timeoutMs,
                                 const std::atomic<bool>* cancelFlag);
bool isLikelyThinkingModelName(const std::string& model);
bool isOllamaMandatoryLowThinkModel(const std::string& model);
bool isSlowerCloudReasoningModel(const std::string& model);
bool isVisionRejectionError(int statusCode, const std::string& responseBody);
std::string sanitizeErrorSnippet(std::string s);
std::string formatTokenUsage(int inTok, int outTok, int imgTok = 0, int thoughtTok = 0, int cachedTok = 0);

CloudConnectorKind detectCloudConnector(const std::string& endpoint);
const char* cloudConnectorDisplayTag(CloudConnectorKind kind);
std::string buildGeminiNativeUrl(const std::string& endpoint, const std::string& model);
std::string buildGeminiNativeStreamUrl(const std::string& endpoint, const std::string& model);
std::string chooseDefaultReasoningEffort(const std::string& endpoint, const std::string& model);
std::string extractApiErrorMessage(int statusCode, const std::string& responseBody);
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
ChatCallResponse executeChatCompletion(const ChatCallRequest& req);

// Stateful <think>...</think> stripper safe across arbitrary streaming chunk boundaries.
class ThinkTagStreamFilter {
public:
    void feed(const std::string& in, const std::function<void(const std::string&)>& emit);
    void flush(const std::function<void(const std::string&)>& emit);

private:
    bool inThink_ = false;
    bool skipLeadingWs_ = true;
    std::string pending_;
};

// Incremental SSE / NDJSON text-delta extractor for OpenAI-compatible, Gemini Native & Ollama Native streams.
class SseDeltaExtractor {
public:
    explicit SseDeltaExtractor(CloudConnectorKind kind);
    void feed(const char* data, size_t len, const std::function<void(const std::string&)>& onText);
    void finish(const std::function<void(const std::string&)>& onText);
    bool sawAnySseLine() const { return sawSseData_; }
    const std::string& usageSummary() const { return usageSummary_; }
    const std::string& streamError() const { return streamError_; }
    const std::string& finishReason() const { return finishReason_; }
    bool truncated() const { return truncated_; }

private:
    void processLine(const std::string& line, const std::function<void(const std::string&)>& onText);

    CloudConnectorKind kind_ = CloudConnectorKind::GenericOpenAi;
    std::string lineBuf_;
    std::string rawFallback_;
    bool sawSseData_ = false;
    bool done_ = false;
    bool truncated_ = false;
    std::string usageSummary_;
    std::string streamError_;
    std::string finishReason_;
    ThinkTagStreamFilter thinkFilter_;
};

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

ChatCallResponse executeChatCompletionStream(const ChatCallRequest& req,
                                             const std::function<void(const std::string&)>& onDelta);

// LLM protocol & prompt helpers (ai_protocol.cpp / ai_prompts.cpp)
std::string stripThinkBlocks(std::string s);
double computeOcrWordRelPos(const OcrHit& hit);
double computeHighlightRelPos(const HighlightedText& sent, double fallbackRelPos);
std::vector<std::pair<std::string, std::string>> parseRawAlignmentPairs(const JsonValue& arrVal);

enum class LlmJsonParseStatus {
    Ok = 0,
    OkSalvaged,     // Recovered valid core fields from a truncated / tail-corrupted JSON object
    EmptyResponse,  // Valid JSON object where the model intentionally reported no word/content
    InvalidJson     // Could not extract/parse usable JSON
};

bool parseLlmJsonObject(const std::string& rawLlm,
                        JsonValue& outObj,
                        std::string* outDiagError = nullptr,
                        bool* outSalvaged = nullptr);
LlmJsonParseStatus parseAiExplainJsonDetailed(const std::string& rawLlm,
                                              const OcrHit& ocrHit,
                                              AiExplainResult& out,
                                              std::string* outDiagError = nullptr,
                                              size_t* outRawAlignCount = nullptr);
// Incrementally extracts completed early fields (word, phonetic, lemma, dict_def, context_meaning)
// from a streaming hover JSON prefix once `"in_sentence"` begins streaming.
bool tryExtractPartialStreamingHoverJson(const std::string& accumulatedJson,
                                         const std::string& fallbackWord,
                                         AiExplainResult& outPartial);
// Incrementally extracts completed `context_meaning`, optional `in_sentence` + cleaned `sentence`,
// and any in-progress decoded `translation` prefix (with zero raw bracket flicker) from a streaming
// FastHoverTranslate JSON prefix.
struct FastTranslateStreamState {
    std::string contextMeaning;
    bool hasInSentence = false;
    bool inSentence = true;
    HighlightedText cleanedSentence;
    HighlightedText partialTranslation;
};
bool tryExtractStreamingFastTranslateProgress(const std::string& accumulatedJson,
                                              const std::string& targetWord,
                                              FastTranslateStreamState& outState);
bool tryExtractStreamingFastTranslateProgress(const std::string& accumulatedJson,
                                              std::string& outContextMeaning,
                                              HighlightedText& outPartialTranslation);
bool tryExtractPartialFastTranslateJson(const std::string& accumulatedJson,
                                        std::string& outContextMeaning);

std::string buildPromptExamplesForHover(const std::string& targetLang, bool includeAlignments = true);
std::string buildPromptExampleJson(const std::string& targetLang);
std::string buildLocalHoverSystemPrompt(const std::string& targetLang,
                                        bool hasImage,
                                        const std::string& sourceHintLine);
std::string buildSentenceCleanupPromptRule(bool hasImage);
std::string buildAlignmentPromptRule(bool withInSentence);
std::string buildDictGapPromptRule(const std::string& targetLang);
std::string formatDictGapHintForPrompt(const DictEntry* initialDict, const std::string& word,
                                       bool ocrLowConfidence = false,
                                       bool isStandaloneSearch = false);
std::string sanitizeAiDictDef(const std::string& rawDef);
std::string buildMarkedOcrExcerptBlock(const OcrHit& ocrHit, double ocrRelPos);
std::string buildSourceHintLine(const AppConfig& cfg);
std::string buildVisionUserPrompt(const std::string& lead,
                                  const std::string& visionScreenContextBlock,
                                  const OcrHit& ocrHit,
                                  bool ocrHasSafeSentence,
                                  const std::string& dictGapHint);
std::string buildVisionStage1SystemPrompt(const std::string& targetLang,
                                          const std::string& sourceHintLine,
                                          const std::string& dictGapRule);
std::string buildCloudHoverSystemPrompt(const std::string& targetLang,
                                        bool hasImage,
                                        const std::string& sourceHintLine,
                                        const std::string& dictGapRule,
                                        const std::string& hoverExamples,
                                        bool includeAlignments = true);
std::string buildStandaloneContextSystemPrompt(const std::string& targetLang,
                                               const std::string& dictGapRule,
                                               const std::string& hoverExamples);
std::string buildSplitTranslatorSystemPrompt(const std::string& targetLang,
                                             const std::string& dictGapRule,
                                             const std::string& exampleJson);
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

} // namespace hoverdict::ai_detail
