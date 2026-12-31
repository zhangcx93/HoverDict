#include "test_harness.h"

#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "ai/local_runtime.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/json_lite.h"
#include "common/toon.h"
#include "ui/settings_presets.h"

#include <fstream>
#include <string>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::ai_detail;

void testAiEndpointNormalizationAndConnectors() {
    struct UrlPair { const char* input; const char* expected; };

    const UrlPair kNormCases[] = {
        { "127.0.0.1:11434",                "http://127.0.0.1:11434" },
        { "http://0.0.0.0:11434/",          "http://127.0.0.1:11434" },
        { "http://localhost:11434/v1/",     "http://localhost:11434/v1" },
        { "   ",                            "" }
    };
    for (const auto& c : kNormCases) {
        EXPECT_EQ(normalizeEndpointUrl(c.input), std::string(c.expected));
    }

    const UrlPair kOllamaUrlCases[] = {
        { "http://127.0.0.1:11434",                     "http://127.0.0.1:11434/api/chat" },
        { "http://127.0.0.1:11434/v1",                  "http://127.0.0.1:11434/api/chat" },
        { "http://127.0.0.1:11434/v1/chat/completions", "http://127.0.0.1:11434/api/chat" },
        { "http://127.0.0.1:11434/api/generate",        "http://127.0.0.1:11434/api/chat" },
        { "http://0.0.0.0:11434/v1/",                   "http://127.0.0.1:11434/api/chat" },
        { "http://[::1]:11434/v1/chat/completions",     "http://[::1]:11434/api/chat" },
        { "http://192.168.1.50:11434",                  "http://192.168.1.50:11434/api/chat" }
    };
    for (const auto& c : kOllamaUrlCases) {
        EXPECT_EQ(buildOllamaNativeUrl(c.input), std::string(c.expected));
    }

    const UrlPair kOpenAiUrlCases[] = {
        { "http://127.0.0.1:1234",                      "http://127.0.0.1:1234/v1/chat/completions" },
        { "http://127.0.0.1:1234/v1",                   "http://127.0.0.1:1234/v1/chat/completions" },
        { "http://127.0.0.1:1234/v1/",                  "http://127.0.0.1:1234/v1/chat/completions" },
        { "http://127.0.0.1:1234/v1/chat/completions",  "http://127.0.0.1:1234/v1/chat/completions" },
        { "http://127.0.0.1:11434/api/chat",            "http://127.0.0.1:11434/v1/chat/completions" }
    };
    for (const auto& c : kOpenAiUrlCases) {
        EXPECT_EQ(normalizeOpenAiChatUrl(c.input), std::string(c.expected));
    }

    struct GemUrlCase { const char* ep; const char* model; const char* expected; };
    const GemUrlCase kGemUrls[] = {
        { "https://generativelanguage.googleapis.com/v1beta", "gemini-3.5-flash-lite",
          "https://generativelanguage.googleapis.com/v1beta/models/gemini-3.5-flash-lite:generateContent" },
        { "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions", "models/gemini-3.6-flash",
          "https://generativelanguage.googleapis.com/v1beta/models/gemini-3.6-flash:generateContent" },
        { "https://generativelanguage.googleapis.com/v1beta/models/gemini-3.5-flash-lite:generateContent", "gemini-3.5-flash-lite",
          "https://generativelanguage.googleapis.com/v1beta/models/gemini-3.5-flash-lite:generateContent" }
    };
    for (const auto& c : kGemUrls) {
        EXPECT_EQ(buildGeminiNativeUrl(c.ep, c.model), std::string(c.expected));
    }
    EXPECT_EQ(buildGeminiNativeStreamUrl("https://generativelanguage.googleapis.com/v1beta", "gemini-3.5-flash-lite"),
              std::string("https://generativelanguage.googleapis.com/v1beta/models/gemini-3.5-flash-lite:streamGenerateContent?alt=sse"));

    struct ConnectorRow {
        const char* ep;
        CloudConnectorKind kind;
        bool supportsVision;
        const char* extLabel;
    };
    resetEndpointCapCacheForTests();
    const ConnectorRow kConnectors[] = {
        { "https://generativelanguage.googleapis.com/v1beta",                         CloudConnectorKind::GeminiNative,  true,  "External Local" },
        { "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions", CloudConnectorKind::GeminiNative,  true,  "External Local" },
        { "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions",       CloudConnectorKind::Bailian,       true,  "External Local" },
        { "https://dashscope-intl.aliyuncs.com/compatible-mode/v1/chat/completions",  CloudConnectorKind::Bailian,       true,  "External Local" },
        { "https://ws-0123456789abcdef.cn-beijing.maas.aliyuncs.com/compatible-mode/v1/chat/completions", CloudConnectorKind::Bailian, true, "External Local" },
        { "https://api.openai.com/v1/chat/completions",                               CloudConnectorKind::OpenAiNative,  true,  "External Local" },
        { "https://api.deepseek.com/v1/chat/completions",                             CloudConnectorKind::DeepSeek,      false, "External Local" },
        { "https://openrouter.ai/api/v1/chat/completions",                            CloudConnectorKind::GenericOpenAi, true,  "External Local" },
        { "http://127.0.0.1:18080/v1/chat/completions",                               CloudConnectorKind::GenericOpenAi, true,  "External Local" },
        { "http://127.0.0.1:1234/v1/chat/completions",                                CloudConnectorKind::GenericOpenAi, true,  "LM Studio" },
        { "http://127.0.0.1:11434/v1/chat/completions",                               CloudConnectorKind::OllamaNative,  true,  "Ollama" },
        { "http://127.0.0.1:11434",                                                   CloudConnectorKind::OllamaNative,  true,  "Ollama" },
        { "http://localhost:11434/v1",                                                CloudConnectorKind::OllamaNative,  true,  "Ollama" },
        { "http://127.0.0.1:11435/api/chat",                                          CloudConnectorKind::OllamaNative,  true,  "Ollama" },
        { "http://192.168.1.50:11434/v1/chat/completions",                            CloudConnectorKind::OllamaNative,  true,  "Ollama" }
    };
    for (const auto& r : kConnectors) {
        EXPECT_EQ(detectCloudConnector(r.ep), r.kind);
        EXPECT_EQ(endpointSupportsVision(r.ep), r.supportsVision);
        EXPECT_EQ(inferExternalServerLabel(r.ep), std::string(r.extLabel));
    }
    const char* kBailianEp = "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions";
    EXPECT_TRUE(endpointModelSupportsVision(kBailianEp, "qwen4-35b-a3b"));
    EXPECT_TRUE(endpointModelSupportsVision(kBailianEp, "qwen3.8-flash"));
    EXPECT_FALSE(endpointModelSupportsVision(kBailianEp, "qwen-flash"));
    EXPECT_FALSE(endpointModelSupportsVision(kBailianEp, "qwen-plus"));
    EXPECT_FALSE(endpointModelSupportsVision(kBailianEp, "qwen-mt-plus"));

    struct MatchRow { const char* installed; const char* configured; bool match; };
    const MatchRow kModelMatches[] = {
        { "qwen3:latest",         "qwen3",         true  },
        { "qwen3",                "qwen3:latest",  true  },
        { "library/qwen2.5vl:3b", "Qwen2.5VL:3b",  true  },
        { "qwen3:8b",             "qwen3:4b",      false },
        { "qwen3:8b",             "qwen3",         false }
    };
    for (const auto& r : kModelMatches) {
        EXPECT_EQ(ollamaModelNameMatches(r.installed, r.configured), r.match);
    }

    const std::string gem402 = R"([{"error":{"code":402,"message":"Your prepayment credits are depleted. Please go to AI Studio at https://ai.studio/projects to manage your project and billing.","status":"FAILED_PRECONDITION"}}])";
    EXPECT_EQ(extractApiErrorMessage(402, gem402), std::string("HTTP 402: Your prepayment credits are depleted."));
    EXPECT_EQ(extractApiErrorMessage(401, R"({"error":{"message":"Incorrect API key provided."}})"),
              std::string("HTTP 401: Incorrect API key provided."));
    EXPECT_TRUE(extractApiErrorMessage(503, "").find("503") != std::string::npos);
    EXPECT_TRUE(extractApiErrorMessage(429, "").find("429") != std::string::npos);
}

void testAiPayloadBuildersAndResponseParsers() {
    const std::vector<uint8_t> dummyJpeg{ 0xFF, 0xD8, 0xFF, 0xD9 };

    // 1. Gemini Native wire payloads: TOON omits responseSchema/responseMimeType; Ping/GenericJson keep JSON format
    {
        ChatCallRequest helReq;
        helReq.endpoint = "https://generativelanguage.googleapis.com/v1beta";
        helReq.model = "gemini-helium";
        helReq.userText = "hello";
        helReq.maxTokens = 320;
        helReq.schema = AiJsonSchemaKind::Toon;
        helReq.serviceTier = "flex";
        JsonValue pHelTxt = buildGeminiNativePayload(helReq);
        const auto& gHelTxt = pHelTxt.get("generationConfig");
        EXPECT_FALSE(gHelTxt.has("temperature"));
        EXPECT_FALSE(gHelTxt.has("responseSchema"));
        EXPECT_FALSE(gHelTxt.has("responseMimeType"));
        EXPECT_EQ(pHelTxt.get("serviceTier").asString(), std::string("flex"));

        helReq.jpegImage = &dummyJpeg;
        helReq.serviceTier = nullptr;
        JsonValue pHelVisToon = buildGeminiNativePayload(helReq);
        const auto& gHelVisToon = pHelVisToon.get("generationConfig");
        EXPECT_FALSE(gHelVisToon.has("responseMimeType"));
        EXPECT_FALSE(gHelVisToon.has("responseSchema"));
        EXPECT_EQ(gHelVisToon.get("mediaResolution").asString(), std::string("MEDIA_RESOLUTION_LOW"));

        helReq.schema = AiJsonSchemaKind::GenericJson;
        JsonValue pHelVisJson = buildGeminiNativePayload(helReq);
        EXPECT_EQ(pHelVisJson.get("generationConfig").get("responseMimeType").asString(),
                  std::string("application/json"));
        EXPECT_FALSE(pHelVisJson.get("generationConfig").has("responseSchema"));

        ChatCallRequest stdReq;
        stdReq.endpoint = "https://generativelanguage.googleapis.com/v1beta";
        stdReq.model = "gemini-3.5-flash-lite";
        stdReq.systemPrompt = "sys";
        stdReq.userText = "usr";
        stdReq.schema = AiJsonSchemaKind::Toon;
        stdReq.maxTokens = 512;
        JsonValue pHover = buildGeminiNativePayload(stdReq);
        EXPECT_TRUE(pHover.has("systemInstruction") && pHover.has("contents"));
        EXPECT_FALSE(pHover.get("generationConfig").has("responseSchema"));
        EXPECT_FALSE(pHover.get("generationConfig").has("responseMimeType"));
        EXPECT_EQ(pHover.get("generationConfig").get("temperature").asDouble(1.0), 0.0);
        EXPECT_FALSE(pHover.get("generationConfig").has("mediaResolution"));

        stdReq.jpegImage = &dummyJpeg;
        stdReq.imageDetail = "low";
        EXPECT_EQ(buildGeminiNativePayload(stdReq).get("generationConfig").get("mediaResolution").asString(),
                  std::string("MEDIA_RESOLUTION_LOW"));
        stdReq.imageDetail = nullptr;
        EXPECT_EQ(buildGeminiNativePayload(stdReq).get("generationConfig").get("mediaResolution").asString(),
                  std::string("MEDIA_RESOLUTION_MEDIUM"));

        ChatCallRequest pingReq = stdReq;
        pingReq.jpegImage = nullptr;
        pingReq.maxTokens = 128;
        pingReq.schema = AiJsonSchemaKind::Ping;
        pingReq.model = "gemini-2.5-pro";
        const JsonValue pPing = buildGeminiNativePayload(pingReq);
        EXPECT_TRUE(pPing.get("generationConfig").get("maxOutputTokens").asInt(0) >= 512);
        EXPECT_EQ(pPing.get("generationConfig").get("responseMimeType").asString(), std::string("application/json"));
        EXPECT_TRUE(pPing.get("generationConfig").get("responseSchema").get("properties").has("ok"));
    }

    // 2. OpenAI-compatible & Ollama Native payload builders (Toon vs Ping / GenericJson)
    {
        ChatCallRequest req;
        req.endpoint = "https://api.openai.com/v1/chat/completions";
        req.model = "gpt-4o-mini";
        req.systemPrompt = "sys";
        req.userText = "usr";
        req.jpegImage = &dummyJpeg;
        req.imageDetail = "low";
        req.schema = AiJsonSchemaKind::Toon;
        req.maxTokens = 512;

        JsonValue p4o = buildOpenAiCompatiblePayload(req, CloudConnectorKind::OpenAiNative);
        EXPECT_EQ(p4o.get("max_tokens").asInt(), 512);
        EXPECT_EQ(p4o.get("temperature").asDouble(1.0), 0.0);
        EXPECT_FALSE(p4o.has("max_completion_tokens") || p4o.has("reasoning_effort") || p4o.has("response_format"));
        EXPECT_EQ(p4o.get("messages").asArray()[1].get("content").asArray()[1].get("image_url").get("detail").asString(),
                  std::string("low"));

        req.model = "gpt-5-mini";
        JsonValue p5 = buildOpenAiCompatiblePayload(req, CloudConnectorKind::OpenAiNative);
        EXPECT_TRUE(p5.get("max_completion_tokens").asInt(0) >= 512);
        EXPECT_FALSE(p5.has("max_tokens") || p5.has("temperature") || p5.has("response_format"));
        EXPECT_EQ(p5.get("reasoning_effort").asString(), std::string("minimal"));

        ChatCallRequest oaiPing = req;
        oaiPing.jpegImage = nullptr;
        oaiPing.maxTokens = 128;
        oaiPing.schema = AiJsonSchemaKind::Ping;
        oaiPing.model = "o3-mini";
        const JsonValue pO3Ping = buildOpenAiCompatiblePayload(oaiPing, CloudConnectorKind::OpenAiNative);
        EXPECT_TRUE(pO3Ping.get("max_completion_tokens").asInt(0) >= 512);
        EXPECT_EQ(pO3Ping.get("response_format").get("type").asString(), std::string("json_schema"));
        EXPECT_TRUE(pO3Ping.get("response_format").get("json_schema").get("strict").asBool());

        req.endpoint = "https://api.deepseek.com/v1/chat/completions";
        req.model = "deepseek-chat";
        JsonValue pDsToon = buildOpenAiCompatiblePayload(req, CloudConnectorKind::DeepSeek);
        EXPECT_TRUE(pDsToon.get("messages").asArray()[1].get("content").isString());
        EXPECT_FALSE(pDsToon.has("response_format") || pDsToon.has("reasoning_effort"));
        req.schema = AiJsonSchemaKind::Ping;
        EXPECT_EQ(buildOpenAiCompatiblePayload(req, CloudConnectorKind::DeepSeek).get("response_format").get("type").asString(),
                  std::string("json_object"));

        req.model = "deepseek-reasoner";
        JsonValue pDsR = buildOpenAiCompatiblePayload(req, CloudConnectorKind::DeepSeek);
        EXPECT_TRUE(pDsR.get("max_tokens").asInt(0) >= 1024);
        EXPECT_FALSE(pDsR.has("temperature") || pDsR.has("response_format"));

        ChatCallRequest blReq;
        blReq.endpoint = "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions";
        blReq.model = "qwen4-35b-a3b";
        blReq.systemPrompt = "sys";
        blReq.userText = "usr";
        blReq.jpegImage = &dummyJpeg;
        blReq.imageDetail = "medium";
        blReq.schema = AiJsonSchemaKind::Toon;
        blReq.maxTokens = 512;
        JsonValue pBl = buildOpenAiCompatiblePayload(blReq, CloudConnectorKind::Bailian);
        EXPECT_TRUE(pBl.has("enable_thinking") && !pBl.get("enable_thinking").asBool(true));
        EXPECT_FALSE(pBl.has("response_format"));
        EXPECT_TRUE(pBl.get("messages").asArray()[1].get("content").isArray());
        EXPECT_FALSE(pBl.get("messages").asArray()[1].get("content").asArray()[0].get("image_url").has("detail"));

        blReq.imageDetail = "low";
        JsonValue pBlLowImg = buildOpenAiCompatiblePayload(blReq, CloudConnectorKind::Bailian);
        EXPECT_EQ(pBlLowImg.get("messages").asArray()[1].get("content").asArray()[0].get("image_url").get("detail").asString(),
                  std::string("low"));

        blReq.preferLowThinking = true;
        blReq.schema = AiJsonSchemaKind::GenericJson;
        JsonValue pBlLow = buildOpenAiCompatiblePayload(blReq, CloudConnectorKind::Bailian);
        EXPECT_TRUE(pBlLow.get("enable_thinking").asBool(false));
        EXPECT_EQ(pBlLow.get("thinking_budget").asInt(0), 256);
        EXPECT_EQ(pBlLow.get("response_format").get("type").asString(), std::string("json_object"));

        blReq.schema = AiJsonSchemaKind::Toon;
        blReq.model = "qwen-flash"; // Legacy text-only alias omits image_url cleanly
        EXPECT_TRUE(buildOpenAiCompatiblePayload(blReq, CloudConnectorKind::Bailian).get("messages").asArray()[1].get("content").isString());
        blReq.model = "qwen4-35b-a3b";
        blReq.preferLowThinking = false;

        const std::vector<uint8_t> wavBytes{ 'R', 'I', 'F', 'F' };
        blReq.jpegImage = nullptr;
        blReq.audioBytes = &wavBytes;
        blReq.audioMimeType = "audio/wav";
        blReq.audioFormatTag = "wav";
        blReq.schema = AiJsonSchemaKind::None;
        JsonValue pBlAud = buildOpenAiCompatiblePayload(blReq, CloudConnectorKind::Bailian);
        const std::string audData = pBlAud.get("messages").asArray()[1].get("content").asArray()[0]
                                          .get("input_audio").get("data").asString();
        EXPECT_EQ(audData.rfind("data:audio/wav;base64,", 0), static_cast<size_t>(0));

        ChatCallRequest genReq;
        genReq.model = "qwen3.5-4b";
        genReq.userText = "usr";
        genReq.schema = AiJsonSchemaKind::Toon;
        genReq.endpoint = "http://127.0.0.1:18080/v1/chat/completions";
        JsonValue pLoc = buildOpenAiCompatiblePayload(genReq, CloudConnectorKind::GenericOpenAi);
        EXPECT_FALSE(pLoc.has("response_format"));
        EXPECT_TRUE(pLoc.get("cache_prompt").asBool(false));

        genReq.schema = AiJsonSchemaKind::Ping;
        EXPECT_EQ(buildOpenAiCompatiblePayload(genReq, CloudConnectorKind::GenericOpenAi).get("response_format").get("type").asString(),
                  std::string("json_schema"));
        genReq.endpoint = "https://openrouter.ai/api/v1/chat/completions";
        EXPECT_EQ(buildOpenAiCompatiblePayload(genReq, CloudConnectorKind::GenericOpenAi).get("response_format").get("type").asString(),
                  std::string("json_object"));

        // Ollama Native payload
        ChatCallRequest olReq;
        olReq.model = "qwen3.5:4b";
        olReq.userText = "usr";
        olReq.jpegImage = &dummyJpeg;
        olReq.schema = AiJsonSchemaKind::Toon;
        olReq.maxTokens = 512;
        JsonValue pOl = buildOllamaNativePayload(olReq, false, true, nullptr, false, false, 0);
        EXPECT_FALSE(pOl.get("stream").asBool(true));
        EXPECT_TRUE(pOl.get("think").isBool() && !pOl.get("think").asBool(true));
        EXPECT_FALSE(pOl.has("format"));
        EXPECT_EQ(pOl.get("options").get("temperature").asDouble(1.0), 0.0);
        const std::string olImg0 = pOl.get("messages").asArray().back().get("images").asArray()[0].asString();
        EXPECT_TRUE(!olImg0.empty() && olImg0.rfind("data:", 0) != 0);

        olReq.schema = AiJsonSchemaKind::Ping;
        JsonValue pOlPing = buildOllamaNativePayload(olReq, false, true, nullptr, false, false, 0);
        EXPECT_TRUE(pOlPing.get("format").isObject() && pOlPing.get("format").get("properties").has("ok"));
        JsonValue pOlLow = buildOllamaNativePayload(olReq, false, true, "low", true, false, 1536);
        EXPECT_EQ(pOlLow.get("think").asString(), std::string("low"));
        EXPECT_EQ(pOlLow.get("format").asString(), std::string("json"));
        EXPECT_TRUE(pOlLow.get("options").get("num_predict").asInt(0) >= 1536);
    }

    // 3. Shared CToon codec invariants (indexed pipe tables, missing-delimiter inference, backslashes, leading dialogue quotes, salvage)
    {
        ToonWriter w;
        w.setStr("word", "cache.db");
        w.setStr("path", "C:\\Users\\pi\\cache.db");
        ToonMutArr arr = w.addArray("a");
        arr.addObj().setInt("i", 1).setStr("s", "true").setStr("t", "真");
        arr.addObj().setInt("i", 2).setStr("s", "C:\\Users\\pi").setStr("t", "用户目录");
        const std::string encoded = w.encode(ToonDelimiter::Pipe);

        ToonDoc rt;
        EXPECT_TRUE(ToonDoc::parse(encoded, rt));
        EXPECT_EQ(rt.root().getStr("path"), std::string("C:\\Users\\pi\\cache.db"));
        const auto rtPairs = rt.root().getPairs("a");
        EXPECT_EQ(rtPairs.size(), static_cast<size_t>(2));
        if (rtPairs.size() == 2) {
            EXPECT_EQ(rtPairs[0].first, std::string("true"));
            EXPECT_EQ(rtPairs[1].first, std::string("C:\\Users\\pi"));
        }

        // Non-strict LLM output: `<think>`, omitted `|` in `[2]{i|s|t}:`, quoted Windows path, dialogue starting with `"`, truncated tail
        ToonDoc llmDoc;
        bool salvaged = false;
        const std::string rawLlm =
            "<think>reasoning</think>\n"
            "path: \"C:\\Users\\pi\\cache.db\"\n"
            "quote: \"Hello,\" she said with \\alpha_0.\n"
            "glossary[3]{i|s|t}:\n"
            "  1|CUDA|CUDA架构\n"
            "  2|std::vector|标准向量\n"
            "  3|truncated_without_delims";
        EXPECT_TRUE(ToonDoc::parseLlm(rawLlm, llmDoc, nullptr, &salvaged));
        EXPECT_TRUE(salvaged);
        EXPECT_EQ(llmDoc.root().getStr("path"), std::string("C:\\Users\\pi\\cache.db"));
        EXPECT_EQ(llmDoc.root().getStr("quote"), std::string("\"Hello,\" she said with \\alpha_0."));
        EXPECT_EQ(llmDoc.root().getPairs("glossary").size(), static_cast<size_t>(2));

        // Non-strict count-free `[|]` and symbolic `[N|]` array header recovery
        ToonDoc symNDoc, countFreeDoc;
        EXPECT_TRUE(ToonDoc::parseLlm(
            "translation: 春花转瞬即逝的美数日内便凋零。\n"
            "alignments[N|]{i|s|t}:\n"
            "  1|ephemeral|转瞬即逝\n"
            "  2|fades|凋零",
            symNDoc));
        EXPECT_EQ(symNDoc.root().getPairs("alignments").size(), static_cast<size_t>(2));
        EXPECT_TRUE(ToonDoc::parseLlm(
            "a[|]{i|s|t}:\n"
            "  1|political|政治\n"
            "  2|institutions|制度\n"
            "  3|Edo|江户\n"
            "  4|period|时代",
            countFreeDoc));
        EXPECT_EQ(countFreeDoc.root().getPairs("a").size(), static_cast<size_t>(4));

        // Wild LLM pipe-table variations: trailing `||` empty cells, Markdown `|...|` border pipes,
        // unescaped `|` in last cell, empty tail cell `4|of|`, 1-space indent, and leading-quote prose.
        ToonDoc wildTabDoc;
        EXPECT_TRUE(ToonDoc::parseLlm(
            "translation: 春花转瞬即逝，娇艳之美数日便凋零。\n"
            "context_meaning: \"ephemeral\"强调短暂易逝，译文用\"转瞬即逝\"传达其意。\n"
            "alignments[|]{i|s|t}:\n"
            "  1|The||\n"
            "  | 2 | ephemeral | 转瞬即逝 |\n"
            " 3|spring|春\n"
            "  4|of|\n"
            "  5|prob|p(y|x)",
            wildTabDoc));
        EXPECT_EQ(wildTabDoc.root().getStr("translation"), std::string("春花转瞬即逝，娇艳之美数日便凋零。"));
        EXPECT_TRUE(wildTabDoc.root().getStr("context_meaning").find("\"ephemeral\"") == 0);
        const auto wildPairs = wildTabDoc.root().getPairs("alignments");
        EXPECT_EQ(wildPairs.size(), static_cast<size_t>(3));
        if (wildPairs.size() == 3) {
            EXPECT_EQ(wildPairs[0].first, std::string("ephemeral"));
            EXPECT_EQ(wildPairs[0].second, std::string("转瞬即逝"));
            EXPECT_EQ(wildPairs[1].first, std::string("spring"));
            EXPECT_EQ(wildPairs[1].second, std::string("春"));
            EXPECT_EQ(wildPairs[2].first, std::string("prob"));
            EXPECT_EQ(wildPairs[2].second, std::string("p(y|x)"));
        }
    }

    // 3. Gemini Native, OpenAI, and Ollama response parsers
    {
        std::string txt, usage, err, fin;
        bool thinkUsed = false, trunc = false;

        const std::string gemOk =
            R"({"candidates":[{"content":{"parts":[{"thought":true,"text":"secret"},{"text":"{\"word\":\"prompt\"}"}]},"finishReason":"STOP"}],"usageMetadata":{"promptTokenCount":302,"candidatesTokenCount":61,"cachedContentTokenCount":120,"promptTokensDetails":[{"modality":"TEXT","tokenCount":29},{"modality":"IMAGE","tokenCount":273}]}})";
        EXPECT_TRUE(parseGeminiNativeResponse(gemOk, txt, usage, err, &thinkUsed, &trunc, &fin));
        EXPECT_EQ(txt, std::string("{\"word\":\"prompt\"}"));
        EXPECT_EQ(usage, std::string("in=302(img=273) out=61 cached=120"));
        EXPECT_FALSE(trunc || thinkUsed);

        EXPECT_FALSE(parseGeminiNativeResponse(R"({"promptFeedback":{"blockReason":"SAFETY"}})", txt, usage, err));
        EXPECT_TRUE(err.find("SAFETY") != std::string::npos);

        const std::string gemTrunc =
            R"({"candidates":[{"content":{"parts":[{"text":"{\"word\":\"x\""}]},"finishReason":"MAX_TOKENS"}],"usageMetadata":{"promptTokenCount":500,"candidatesTokenCount":100,"thoughtsTokenCount":900}})";
        EXPECT_TRUE(parseGeminiNativeResponse(gemTrunc, txt, usage, err, &thinkUsed, &trunc, &fin));
        EXPECT_TRUE(trunc && !thinkUsed && fin == "MAX_TOKENS" && usage.find("think=900") != std::string::npos);

        const std::string gemThinkExhaust =
            R"({"candidates":[{"content":{"parts":[{"thought":true,"text":"..."}]},"finishReason":"MAX_TOKENS"}],"usageMetadata":{"promptTokenCount":500,"candidatesTokenCount":0,"thoughtsTokenCount":1100}})";
        EXPECT_FALSE(parseGeminiNativeResponse(gemThinkExhaust, txt, usage, err, &thinkUsed, &trunc, &fin));
        EXPECT_TRUE(thinkUsed && trunc);

        const std::string oaiOk =
            R"({"choices":[{"message":{"content":"{\"ok\":true}"}}],"usage":{"prompt_tokens":100,"completion_tokens":20,"prompt_cache_hit_tokens":80}})";
        EXPECT_TRUE(parseOpenAiChatResponse(oaiOk, txt, usage, err, &thinkUsed, &trunc, &fin));
        EXPECT_EQ(usage, std::string("in=100 out=20 cached=80"));
        EXPECT_FALSE(trunc);

        const std::string oaiTrunc =
            R"({"choices":[{"message":{"content":"{\"word\":\"x\""},"finish_reason":"length"}]})";
        EXPECT_TRUE(parseOpenAiChatResponse(oaiTrunc, txt, usage, err, &thinkUsed, &trunc, &fin));
        EXPECT_TRUE(trunc && fin == "length");

        EXPECT_FALSE(parseOpenAiChatResponse(
            R"({"choices":[{"message":{"content":"","reasoning_content":"hmm"},"finish_reason":"length"}]})",
            txt, usage, err, &thinkUsed, &trunc, &fin));
        EXPECT_TRUE(thinkUsed && trunc);

        const std::string ollOk =
            R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"{\"ok\":true}"},"done":true,"prompt_eval_count":90,"eval_count":15})";
        EXPECT_TRUE(parseOllamaNativeResponse(ollOk, txt, usage, err, &thinkUsed, &trunc, &fin));
        EXPECT_EQ(usage, std::string("in=90 out=15"));

        EXPECT_FALSE(parseOllamaNativeResponse(
            R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"","thinking":"loop"},"done":true,"done_reason":"length"})",
            txt, usage, err, &thinkUsed, &trunc, &fin));
        EXPECT_TRUE(thinkUsed && trunc);
        EXPECT_FALSE(parseOllamaNativeResponse(R"({"error":"runner crashed"})", txt, usage, err));
    }
}

void testAiOfficialCloudModesAndPresets() {
    // 1. applyCloudPreset non-overwrite invariant
    const auto& cPre = settings_ui::cloudPresets();
    AiConfig existing;
    existing.cloudModel = "gemini-3.6-flash";
    existing.cloudTranslateModel = "gemini-3.8-flash";
    existing.cloudDecisionModel.clear();
    settings_ui::applyCloudPreset(existing, cPre[1]); // Gemini preset
    EXPECT_EQ(existing.cloudEndpoint, std::string("https://generativelanguage.googleapis.com/v1beta"));
    EXPECT_EQ(existing.cloudModel, std::string("gemini-3.6-flash"));
    EXPECT_EQ(existing.cloudTranslateModel, std::string("gemini-3.8-flash"));
    EXPECT_EQ(existing.cloudDecisionModel, std::string("gemini-decision-2"));
    EXPECT_TRUE(existing.cloudFastPipeline);

    // Switching endpoint to non-fast preset clears cloudFastPipeline without clobbering model
    settings_ui::applyCloudPreset(existing, cPre[2]); // DeepSeek preset
    EXPECT_FALSE(existing.cloudFastPipeline);
    EXPECT_EQ(existing.cloudModel, std::string("gemini-3.6-flash"));

    AiConfig blank;
    blank.cloudModel.clear();
    settings_ui::applyCloudPreset(blank, cPre[1]);
    EXPECT_EQ(blank.cloudModel, std::string("gemini-3.5-flash-lite"));
    EXPECT_EQ(blank.cloudTranslateModel, std::string("gemini-helium"));
    EXPECT_EQ(blank.cloudDecisionModel, std::string("gemini-decision-2"));

    // 2. inferCloudApiMode, applyOfficialCloudApiMode, and legacy 3.6/3.8 -> gemini-helium migration
    AiConfig ai;
    EXPECT_EQ(inferCloudApiMode(ai), CloudApiMode::OpenAiOfficial);

    applyOfficialCloudApiMode(ai, CloudApiMode::GeminiOfficial);
    EXPECT_EQ(ai.cloudApiMode, std::string("gemini"));
    EXPECT_EQ(ai.cloudEndpoint, std::string("https://generativelanguage.googleapis.com/v1beta"));
    EXPECT_EQ(ai.cloudModel, std::string("gemini-3.5-flash-lite"));
    EXPECT_TRUE(ai.cloudFastPipeline);
    EXPECT_EQ(ai.cloudTranslateModel, std::string("gemini-helium"));
    EXPECT_EQ(ai.cloudDecisionModel, std::string("gemini-decision-2"));
    EXPECT_EQ(inferCloudApiMode(ai), CloudApiMode::GeminiOfficial);

    for (const char* legacyTr : { "gemini-3.6-flash", "gemini-3.8-flash" }) {
        AiConfig leg;
        leg.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta";
        leg.cloudModel = "gemini-3.5-flash-lite";
        leg.cloudTranslateModel = legacyTr;
        leg.cloudDecisionModel = "gemini-decision-2";
        EXPECT_EQ(inferCloudApiMode(leg), CloudApiMode::GeminiOfficial);
        applyOfficialCloudApiMode(leg, CloudApiMode::GeminiOfficial);
        EXPECT_EQ(leg.cloudTranslateModel, std::string("gemini-helium"));
    }

    applyOfficialCloudApiMode(ai, CloudApiMode::BailianOfficial);
    EXPECT_EQ(ai.cloudApiMode, std::string("bailian"));
    EXPECT_EQ(ai.cloudEndpoint, std::string("https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions"));
    EXPECT_EQ(ai.cloudModel, std::string("qwen4-35b-a3b"));
    EXPECT_TRUE(ai.cloudFastPipeline);
    EXPECT_EQ(ai.cloudTranslateModel, std::string("qwen3.8-flash"));
    EXPECT_EQ(ai.cloudDecisionModel, std::string("qwen4-35b-a3b"));
    EXPECT_EQ(inferCloudApiMode(ai), CloudApiMode::BailianOfficial);

    AppConfig blOptCfg;
    applyOfficialCloudApiMode(blOptCfg.ai, CloudApiMode::BailianOfficial);
    EXPECT_EQ(findOfficialCloudTranslateOptionIdx(blOptCfg, CloudApiMode::BailianOfficial), 0);
    applyOfficialCloudTranslateOption(blOptCfg, CloudApiMode::BailianOfficial, 1);
    EXPECT_EQ(blOptCfg.ai.cloudTranslateModel, std::string("qwen4-35b-a3b"));
    EXPECT_FALSE(blOptCfg.captionUseLiveTranslate);
    EXPECT_EQ(findOfficialCloudTranslateOptionIdx(blOptCfg, CloudApiMode::BailianOfficial), 1);
    applyOfficialCloudTranslateOption(blOptCfg, CloudApiMode::BailianOfficial, 2);
    EXPECT_EQ(blOptCfg.ai.cloudTranslateModel, std::string("qwen3.8-flash"));
    EXPECT_TRUE(blOptCfg.captionUseLiveTranslate);
    EXPECT_EQ(findOfficialCloudTranslateOptionIdx(blOptCfg, CloudApiMode::BailianOfficial), 2);

    AiConfig blankBailian;
    blankBailian.cloudModel.clear();
    settings_ui::applyCloudPreset(blankBailian, cPre[4]); // Bailian preset
    EXPECT_EQ(blankBailian.cloudEndpoint, std::string("https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions"));
    EXPECT_EQ(blankBailian.cloudModel, std::string("qwen4-35b-a3b"));
    EXPECT_TRUE(blankBailian.cloudFastPipeline);

    applyOfficialCloudApiMode(ai, CloudApiMode::OpenAiOfficial);
    EXPECT_EQ(ai.cloudApiMode, std::string("openai"));
    EXPECT_EQ(ai.cloudEndpoint, std::string("https://api.openai.com/v1/chat/completions"));
    EXPECT_EQ(ai.cloudModel, std::string("gpt-4o-mini"));
    EXPECT_FALSE(ai.cloudFastPipeline);
    EXPECT_TRUE(ai.cloudTranslateModel.empty() && ai.cloudDecisionModel.empty());
    EXPECT_EQ(inferCloudApiMode(ai), CloudApiMode::OpenAiOfficial);

    AiConfig customGem;
    customGem.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta";
    customGem.cloudModel = "gemini-3.8-pro";
    EXPECT_EQ(inferCloudApiMode(customGem), CloudApiMode::Custom);

    AiConfig deepseek;
    deepseek.cloudEndpoint = "https://api.deepseek.com/v1/chat/completions";
    deepseek.cloudModel = "deepseek-chat";
    EXPECT_EQ(inferCloudApiMode(deepseek), CloudApiMode::Custom);

    // 3. isAiEffectivelyConfigured invariants across providers
    AppConfig effCfg;
    effCfg.ai.enabled = true;
    effCfg.ai.provider = "cloud_api";
    applyOfficialCloudApiMode(effCfg.ai, CloudApiMode::GeminiOfficial);
    effCfg.ai.cloudApiKey.clear();
    EXPECT_FALSE(isAiEffectivelyConfigured(effCfg));
    effCfg.ai.cloudApiKey = "AIza-test-key";
    EXPECT_TRUE(isAiEffectivelyConfigured(effCfg));

    AppConfig extUnconf;
    extUnconf.ai.provider = "external_local";
    extUnconf.ai.externalModel.clear();
    EXPECT_FALSE(isAiEffectivelyConfigured(extUnconf));
    extUnconf.ai.externalModel = "qwen3.5:4b";
    EXPECT_TRUE(isAiEffectivelyConfigured(extUnconf));

    AppConfig offProv;
    offProv.ai.provider = "off";
    EXPECT_FALSE(isAiEffectivelyConfigured(offProv));

    // 4. Official cloud mode auto-heal + UTF-8 BOM & "provider":"ollama" / legacy config migration
    const std::wstring cfgPath = tempTestDirW() + L"hoverdict_ai_connectors_cfg_test.json";
    {
        std::ofstream ofs(fsPathFromWide(cfgPath), std::ios::binary | std::ios::trunc);
        ofs << R"({"ai":{"enabled":true,"provider":"cloud_api","mode":"openai_api","cloud_api_mode":"gemini","cloud_endpoint":"https://old.example/v1","cloud_model":"old-model","cloud_api_key":"AIza-repaired"}})";
    }
    AppConfig healed;
    EXPECT_TRUE(loadConfig(cfgPath, healed));
    EXPECT_EQ(healed.ai.cloudApiMode, std::string("gemini"));
    EXPECT_EQ(healed.ai.cloudEndpoint, std::string("https://generativelanguage.googleapis.com/v1beta"));
    EXPECT_EQ(healed.ai.cloudModel, std::string("gemini-3.5-flash-lite"));
    EXPECT_EQ(healed.ai.cloudTranslateModel, std::string("gemini-helium"));
    EXPECT_EQ(healed.ai.cloudDecisionModel, std::string("gemini-decision-2"));
    EXPECT_TRUE(healed.ai.cloudFastPipeline);
    EXPECT_EQ(healed.ai.cloudApiKey, std::string("AIza-repaired"));

    {
        std::ofstream ofs(fsPathFromWide(cfgPath), std::ios::binary | std::ios::trunc);
        ofs << R"({"ai":{"enabled":true,"provider":"cloud_api","mode":"openai_api","cloud_api_mode":"bailian","cloud_endpoint":"https://old.example/v1","cloud_model":"retired-qwen","cloud_translate_model":"qwen3.8-flash","cloud_api_key":"sk-ws-test"}})";
    }
    AppConfig healedBailian;
    EXPECT_TRUE(loadConfig(cfgPath, healedBailian));
    EXPECT_EQ(healedBailian.ai.cloudApiMode, std::string("bailian"));
    EXPECT_EQ(healedBailian.ai.cloudEndpoint, std::string("https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions"));
    EXPECT_EQ(healedBailian.ai.cloudModel, std::string("qwen4-35b-a3b"));
    EXPECT_EQ(healedBailian.ai.cloudTranslateModel, std::string("qwen3.8-flash"));
    EXPECT_EQ(healedBailian.ai.cloudDecisionModel, std::string("qwen4-35b-a3b"));
    EXPECT_EQ(healedBailian.ai.cloudApiKey, std::string("sk-ws-test"));

    {
        std::ofstream f(fsPathFromWide(cfgPath), std::ios::binary | std::ios::trunc);
        f << "\xEF\xBB\xBF"
          << R"({"ai":{"enabled":true,"provider":"ollama","mode":"openai_api","external_endpoint":"http://127.0.0.1:11434/v1/chat/completions","external_model":"qwen3.5:4b","external_translate_endpoint":"http://127.0.0.1:11435/v1/chat/completions","external_translate_model":"qwen3.5:4b"}})";
    }
    AppConfig bomCfg;
    EXPECT_TRUE(loadConfig(cfgPath, bomCfg));
    EXPECT_EQ(bomCfg.ai.effectiveProvider(), AiProvider::ExternalLocal);
    EXPECT_TRUE(bomCfg.ai.effectiveIsSplit());
    EXPECT_EQ(bomCfg.ai.effectivePrimaryModel(), std::string("qwen3.5:4b"));
    bomCfg.ai.mode = "off";
    EXPECT_EQ(bomCfg.ai.effectiveProvider(), AiProvider::ExternalLocal);

    {
        std::ofstream lf(fsPathFromWide(cfgPath), std::ios::binary | std::ios::trunc);
        lf << R"({"ai":{"enabled":true,"mode":"local_vlm","endpoint":"http://127.0.0.1:11434/v1/chat/completions","model":"qwen2.5vl:3b","managed_llama":{"auto_start":false}}})";
    }
    AppConfig migrated;
    EXPECT_TRUE(loadConfig(cfgPath, migrated));
    EXPECT_EQ(migrated.ai.effectiveProvider(), AiProvider::ExternalLocal);
    EXPECT_EQ(migrated.ai.externalEndpoint, std::string("http://127.0.0.1:11434/v1/chat/completions"));
    EXPECT_EQ(migrated.ai.externalModel, std::string("qwen2.5vl:3b"));
    removeFileIfExistsW(cfgPath);
}
