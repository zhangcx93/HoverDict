#pragma once

#include "ai/ai_client.h"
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
bool isLemmaOfToken(const std::string& candidateBase, const std::string& surfaceToken);
bool tokenHasCjkOrKana(const std::string& s);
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

// Highlight reconciliation & gloss extraction (highlight_reconcile.cpp)
std::string buildCompactNormalizedKey(const std::string& s, bool stripCjkMod = true);
void reconcileTranslationHighlight(HighlightedText& trans,
                                   const std::string& hlField,
                                   const std::string& contextMeaning,
                                   const std::string& sourceWord,
                                   double srcRelPos);
std::string findAlignedTargetHintForWord(
    const HighlightedText& sentence,
    const std::string& targetWord,
    const std::vector<std::pair<std::string, std::string>>& rawPairs);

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

std::string normalizeEndpointUrl(const std::string& endpoint);
std::string normalizeOpenAiChatUrl(const std::string& endpoint);
std::string buildOllamaNativeUrl(const std::string& endpoint);
std::string buildOllamaApiUrl(const std::string& endpoint, const char* apiPath);
void registerConfirmedOllamaEndpoint(const std::string& endpoint);
void resetEndpointCapCacheForTests();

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
                                   int minMaxTokens = 0);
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

private:
    void processLine(const std::string& line, const std::function<void(const std::string&)>& onText);

    CloudConnectorKind kind_ = CloudConnectorKind::GenericOpenAi;
    std::string lineBuf_;
    std::string rawFallback_;
    bool sawSseData_ = false;
    bool done_ = false;
    std::string usageSummary_;
    std::string streamError_;
    ThinkTagStreamFilter thinkFilter_;
};

ChatCallResponse executeChatCompletionStream(const ChatCallRequest& req,
                                             const std::function<void(const std::string&)>& onDelta);

// LLM protocol & prompt helpers (ai_protocol.cpp / ai_connectors.cpp)
std::string stripThinkBlocks(std::string s);
double computeOcrWordRelPos(const OcrHit& hit);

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

bool callChatCompletion(const std::string& endpoint,
                        const std::string& model,
                        const std::string& apiKey,
                        const std::string& systemPrompt,
                        const std::string& userText,
                        const std::vector<uint8_t>* jpegImage,
                        int maxTokens,
                        int timeoutMs,
                        const std::atomic<bool>* cancelFlag,
                        std::string& outAssistantText,
                        std::string& outError,
                        bool requireJson = true,
                        const char* imageDetail = nullptr,
                        AiJsonSchemaKind schema = AiJsonSchemaKind::GenericJson,
                        std::string* outUsageSummary = nullptr,
                        bool* outVisionRejected = nullptr,
                        bool* outTruncated = nullptr,
                        std::string* outFinishReason = nullptr);
std::string buildPromptExamplesForHover(const std::string& targetLang);
std::string buildPromptExampleJson(const std::string& targetLang);
std::string buildLocalHoverSystemPrompt(const std::string& targetLang,
                                        bool hasImage,
                                        const std::string& sourceHintLine);
std::string buildSentenceCleanupPromptRule(bool hasImage);
std::string buildAlignmentPromptRule(bool withInSentence);
std::string buildDictGapPromptRule(const std::string& targetLang);
std::string formatDictGapHintForPrompt(const DictEntry* initialDict, const std::string& word,
                                       bool ocrLowConfidence = false);
std::string sanitizeAiDictDef(const std::string& rawDef);
std::string buildSourceHintLine(const AppConfig& cfg);
bool inputLooksLikeSentence(const std::string& trimmed);
std::string pickAlternateTargetForSameLangInput(const AppConfig& cfg, const std::string& targetLang);
bool inputProbablyMatchesTargetLang(const std::string& text, const std::string& targetLang);

} // namespace hoverdict::ai_detail
