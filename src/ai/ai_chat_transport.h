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

enum class CloudConnectorKind {
    GenericOpenAi = 0,
    GeminiNative  = 1,
    OpenAiNative  = 2,
    DeepSeek      = 3,
    OllamaNative  = 4,
    Bailian       = 5
};

enum class AiJsonSchemaKind {
    None = 0,
    GenericJson,
    HoverExplain,
    HoverExplainFast,
    HoverExplainFastNoTypo,
    HoverExplainLocalTypo,
    FastHoverTranslate,
    VisionStage1,
    WordExplain,
    SentenceTranslate,
    WordAlign,
    Ping,
    CaptionLiveDelta,
    CaptionLocalLines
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
    bool preferLowThinking = false;
    bool allowHedge = true;
    std::string assistantPrefix = {}; // Optional native assistant prefill (e.g. Qwen3-ASR `language <Lang><asr_text><prefix>`)
    bool includeEmptySystemPrompt = false; // Emit `{"role":"system","content":""}` even when `systemPrompt` is empty
    // Optional native multi-turn prior conversation pairs (`{user, assistant}`) emitted before `userText`
    // for zero-bleed dialogue context and automatic llama-server KV prompt-cache reuse.
    std::vector<std::pair<std::string, std::string>> historyTurns = {};
    const char* serviceTier = nullptr; // Optional Gemini serviceTier (e.g. "flex" for 50%-off background tasks)
};

struct ChatCallResponse {
    bool ok = false;
    bool visionRejected = false;
    bool truncated = false;
    std::string finishReason;
    std::string assistantText;
    std::string error;
    std::string usageSummary;
    std::string reasoningText;
};

struct ParsedEndpointUrl {
    std::string hostLower;
    int port = 0;
    std::string pathLower;
    std::string origin;
    bool isHttps = false;
};

bool isNonCapability4xxErrorBody(const std::string& lowBody);
bool isFatalSameEndpointError(const std::string& errText);

ParsedEndpointUrl parseEndpointUrl(const std::string& endpoint);
std::string normalizeEndpointUrl(const std::string& endpoint);
std::string extractEndpointBaseForApi(const std::string& endpoint);
bool isLocalEndpointUrl(const std::string& endpoint);
std::string normalizeOpenAiChatUrl(const std::string& endpoint);
std::string buildOllamaNativeUrl(const std::string& endpoint);
void registerConfirmedOllamaEndpoint(const std::string& endpoint);
void resetEndpointCapCacheForTests();
void resetAdaptiveHedgeStateForTests();

bool isLikelyThinkingModelName(const std::string& model);
bool isOllamaMandatoryLowThinkModel(const std::string& model);
bool isGeminiHeliumModel(const std::string& model);
bool isBailianTextOnlyModelName(const std::string& model);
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

ChatCallResponse executeChatCompletion(const ChatCallRequest& req);
ChatCallResponse executeChatCompletionStream(const ChatCallRequest& req,
                                             const std::function<void(const std::string&)>& onDelta);

// Stateful <think>...</think> stripper & incomplete multi-byte UTF-8 boundary holdback
// safe across arbitrary streaming chunk boundaries.
class ThinkTagStreamFilter {
public:
    explicit ThinkTagStreamFilter(bool preserveLeadingWs = false) : skipLeadingWs_(!preserveLeadingWs) {}
    void feed(const std::string& in, const std::function<void(const std::string&)>& emit);
    void flush(const std::function<void(const std::string&)>& emit);

private:
    bool inThink_ = false;
    bool skipLeadingWs_ = true;
    std::string utf8Carry_;
    std::string pending_;
};

// Incremental SSE / NDJSON text-delta extractor for OpenAI-compatible, Gemini Native & Ollama Native streams.
class SseDeltaExtractor {
public:
    explicit SseDeltaExtractor(CloudConnectorKind kind, bool preserveLeadingWs = false);
    void feed(const char* data, size_t len, const std::function<void(const std::string&)>& onText);
    void finish(const std::function<void(const std::string&)>& onText);
    bool sawAnySseLine() const { return sawSseData_; }
    const std::string& usageSummary() const { return usageSummary_; }
    const std::string& streamError() const { return streamError_; }
    const std::string& finishReason() const { return finishReason_; }
    const std::string& reasoningText() const { return reasoningText_; }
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
    std::string reasoningText_;
    ThinkTagStreamFilter thinkFilter_;
};

std::string stripThinkBlocks(std::string s);
bool parseLlmJsonObject(const std::string& rawLlm,
                        JsonValue& outObj,
                        std::string* outDiagError = nullptr,
                        bool* outSalvaged = nullptr);

} // namespace hoverdict::ai_detail
