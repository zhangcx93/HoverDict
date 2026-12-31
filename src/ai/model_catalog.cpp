#include "ai/model_manager.h"
#include "ai/http_client.h"
#include "ai/model_internal.h"
#include "common/json_lite.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstdio>

namespace hoverdict {

namespace {

using namespace model_detail;

int scoreQuantDefault(const std::string& quantLabel, const std::string& quantHint) {
    std::string q = toLowerAscii(quantLabel);
    if (!quantHint.empty()) {
        std::string h = toLowerAscii(quantHint);
        if (q == h) return 1000;
        if (q.find(h) != std::string::npos) return 800;
    }
    struct Entry { const char* key; int score; };
    static constexpr Entry kScores[] = {
        { "q4_k_m", 500 }, { "ud-q4_k_m", 495 }, { "ud-q4_k_xl", 480 }, { "q4_k_s", 460 },
        { "iq4_xs", 440 }, { "ud-iq4_xs", 440 }, { "q5_k_m", 420 }, { "q6_k", 400 },
        { "q8_0", 350 }, { "iq2", 280 }, { "bf16", 100 }, { "f16", 100 }
    };
    for (const auto& e : kScores) if (q == e.key) return e.score;
    return 200;
}

int scoreMmprojDefault(const std::string& filename) {
    std::string low = toLowerAscii(filename);
    if (low == "mmproj-f16.gguf") return 500;
    if (low == "mmproj-bf16.gguf") return 460;
    struct Entry { const char* key; int score; };
    static constexpr Entry kScores[] = { { "f16", 480 }, { "bf16", 440 }, { "q8_0", 420 }, { "f32", 200 } };
    for (const auto& e : kScores) if (low.find(e.key) != std::string::npos) return e.score;
    return 300;
}

bool parseGatedField(const JsonValue& g) {
    return g.isBool() ? g.asBool(false) : (g.isString() && !g.asString().empty() && g.asString() != "false");
}

bool isMultiShardFilename(const std::string& filename) {
    std::string low = toLowerAscii(filename);
    return low.find("-0000") != std::string::npos && low.find("-of-") != std::string::npos;
}

bool isAuxiliaryGguf(const std::string& filename) {
    std::string low = toLowerAscii(extractFileName(filename));
    return low.rfind("mtp-", 0) == 0 || low.rfind("imatrix", 0) == 0 ||
           low.find("draft") != std::string::npos;
}

uint64_t parseJsonU64(const JsonValue& v) {
    return static_cast<uint64_t>(std::max(0.0, v.asDouble(0.0)));
}

} // namespace

std::string formatBytesHuman(uint64_t bytes) {
    char buf[48]{};
    const double d = static_cast<double>(bytes);
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) snprintf(buf, sizeof(buf), "%.2f GB", d / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ULL * 1024ULL)      snprintf(buf, sizeof(buf), "%.0f MB", d / (1024.0 * 1024.0));
    else if (bytes >= 1024ULL)                snprintf(buf, sizeof(buf), "%.1f KB", d / 1024.0);
    else                                      snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    return buf;
}

std::string sanitizeModelSlug(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    bool prevDash = false;
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_') {
            out.push_back(static_cast<char>(c));
            prevDash = false;
        } else if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
            prevDash = false;
        } else if (!out.empty() && !prevDash) {
            out.push_back('-');
            prevDash = true;
        }
    }
    while (!out.empty() && (out.back() == '-' || out.back() == '.')) out.pop_back();
    if (out.empty()) out = "custom-model";
    if (out.size() > 64) out.resize(64);
    return out;
}

bool isDedicatedMtModelName(const std::string& nameOrRepo) {
    std::string low = toLowerAscii(nameOrRepo);
    static constexpr const char* kMtKeys[] = { "hy-mt", "hunyuan-mt", "translategemma", "qwen-mt" };
    for (const char* k : kMtKeys) if (low.find(k) != std::string::npos) return true;
    return false;
}

bool isSpeechModelName(const std::string& nameOrRepo) {
    std::string low = toLowerAscii(nameOrRepo);
    static constexpr const char* kAsrKeys[] = {
        "qwen3-asr", "qwen2-audio", "fun-asr", "paraformer", "whisper", "sensevoice", "-asr-"
    };
    for (const char* k : kAsrKeys) if (low.find(k) != std::string::npos) return true;
    return low.size() >= 4 && low.compare(low.size() - 4, 4, "-asr") == 0;
}

bool isTtsModelName(const std::string& nameOrRepo) {
    std::string low = toLowerAscii(nameOrRepo);
    static constexpr const char* kTtsKeys[] = {
        "kokoro", "lfm3-audio", "lfm2-audio", "lfm-audio", "tiny-voca", "tinyvoca",
        "qwen3-tts", "cosyvoice", "pocket-tts", "soprano-80m", "soprano-tts", "zonos", "chatterbox",
        "reverb-tts", "orpheus-tts", "-tts-"
    };
    for (const char* k : kTtsKeys) if (low.find(k) != std::string::npos) return true;
    return low.size() >= 4 && low.compare(low.size() - 4, 4, "-tts") == 0;
}

void parseMarketInput(const std::string& rawInput, std::string& outRepoOrQuery, std::string& outQuantHint) {
    outRepoOrQuery.clear();
    outQuantHint.clear();
    std::string s = trimAscii(rawInput);
    if (s.empty()) return;

    static constexpr const char* kPrefixes[] = {
        "https://huggingface.co/", "http://huggingface.co/", "huggingface.co/",
        "https://hf-mirror.com/", "http://hf-mirror.com/", "hf-mirror.com/"
    };
    for (const char* p : kPrefixes) {
        size_t len = std::char_traits<char>::length(p);
        if (toLowerAscii(s).rfind(p, 0) == 0) { s = s.substr(len); break; }
    }

    if (size_t qpos = s.find('?'); qpos != std::string::npos) s.resize(qpos);
    if (size_t hpos = s.find('#'); hpos != std::string::npos) s.resize(hpos);
    while (!s.empty() && s.back() == '/') s.pop_back();

    size_t colon = s.rfind(':');
    size_t slash = s.find('/');
    if (colon != std::string::npos && (slash == std::string::npos || colon > slash)) {
        outQuantHint = trimAscii(s.substr(colon + 1));
        s = trimAscii(s.substr(0, colon));
    }
    if (slash != std::string::npos) {
        if (size_t slash2 = s.find('/', slash + 1); slash2 != std::string::npos) s.resize(slash2);
    }
    outRepoOrQuery = s;
}

const std::vector<OfficialModelSpec>& getOfficialModelCatalog() {
    static constexpr uint64_t kMB = 1024ULL * 1024ULL;
    using R = ModelRole;
    static const std::vector<OfficialModelSpec> kCatalog = {
        { "qwen3.5-9b-q4_k_m", "Qwen3.5 9B", "qwen3.5-9b", R::VisionAndTranslate, false, true,
          "Recommended", "8-12 GB VRAM", "unsloth/Qwen3.5-9B-GGUF",
          "Qwen3.5-9B-Q4_K_M.gguf", "mmproj-F16.gguf", (5417ULL + 876ULL) * kMB, 7.5f, 5, 4,
          "Pareto all-in-one champion: fluent EN<->ZH translation + crisp visual OCR in one model." },
        { "hy-mt3-7b-q4_k_m", "Hy-MT3 7B", "hy-mt3-7b", R::TranslatorOnly, true, true,
          "Best Translator", "6-8 GB VRAM (+VLM)", "tencent/Hy-MT3-7B-GGUF",
          "Hy-MT3-7B-Q4_K_M.gguf", "", 4907ULL * kMB, 5.8f, 5, 5,
          "SOTA 102-language translator with exact [[highlight]] support; pairs great with Qwen3-VL 4B." },
        { "qwen3-vl-4b", "Qwen3-VL 4B", "qwen3-vl-4b", R::VisionAndTranslate, false, false,
          "Fast Vision", "4-6 GB VRAM", "Qwen/Qwen3-VL-4B-Instruct-GGUF",
          "Qwen3VL-4B-Instruct-Q4_K_M.gguf", "mmproj-Qwen3VL-4B-Instruct-F16.gguf", (2382ULL + 797ULL) * kMB, 4.0f, 3, 5,
          "Proven ultra-accurate word/sentence detector; ideal Vision front-end paired with Hy-MT3." },
        { "hy-mt3-1.8b-q4_k_m", "Hy-MT3 1.8B", "hy-mt3-1.8b", R::TranslatorOnly, true, true,
          "Ultra-Light MT", "2 GB VRAM (+VLM)", "tencent/Hy-MT3-1.8B-GGUF",
          "Hy-MT3-1.8B-Q4_K_M.gguf", "", 1286ULL * kMB, 1.8f, 4, 5,
          "Beats commercial translation APIs in just 1.3 GB! Effortless low-VRAM Split upgrade." },
        { "qwen3.5-4b-q4_k_m", "Qwen3.5 4B", "qwen3.5-4b", R::VisionAndTranslate, false, false,
          "Balanced Light", "6 GB+ VRAM", "unsloth/Qwen3.5-4B-GGUF",
          "Qwen3.5-4B-Q4_K_M.gguf", "mmproj-F16.gguf", (2614ULL + 641ULL) * kMB, 4.2f, 4, 5,
          "Next-gen native VLM upgrade over Qwen3-VL 4B with smoother translation at ~4 GB VRAM." },
        { "qwen3-14b-q4_k_m", "Qwen3 14B", "qwen3-14b", R::TranslatorOnly, false, false,
          "Deep Context", "10-12 GB VRAM (+VLM)", "unsloth/Qwen3-14B-GGUF",
          "Qwen3-14B-Q4_K_M.gguf", "", 8585ULL * kMB, 10.0f, 5, 3,
          "Generalist 14B bilingual LLM for idiomatic nuance, slang, and rich contextual notes." },
        { "gemma-4-12b-q4_k_m", "Gemma 4 12B", "gemma-4-12b", R::VisionAndTranslate, false, false,
          "High Quality", "10-12 GB VRAM", "unsloth/gemma-4-12b-it-GGUF",
          "gemma-4-12b-it-Q4_K_M.gguf", "mmproj-F16.gguf", (6792ULL + 167ULL) * kMB, 8.5f, 5, 3,
          "Tiny 167 MB vision tower with strong UI/handwriting reading and natural phrasing." },
        { "qwen3.5-2b-q4_k_m", "Qwen3.5 2B", "qwen3.5-2b", R::VisionAndTranslate, false, false,
          "Ultra-Light", "4 GB VRAM / CPU", "unsloth/Qwen3.5-2B-GGUF",
          "Qwen3.5-2B-Q4_K_M.gguf", "mmproj-F16.gguf", (1222ULL + 637ULL) * kMB, 2.6f, 3, 5,
          "Smallest native VLM for 4 GB laptops or featherweight Vision detection in Split mode." },
        { "gemma-4-26b-a4b-q4_k_m", "Gemma 4 26B-A4B (MoE)", "gemma-4-26b-a4b", R::VisionAndTranslate, false, true,
          "Flagship MoE", "24 GB VRAM", "unsloth/gemma-4-26B-A4B-it-GGUF",
          "gemma-4-26B-A4B-it-UD-Q4_K_M.gguf", "mmproj-F16.gguf", (16162ULL + 1138ULL) * kMB, 19.0f, 5, 4,
          "26B MoE with 4B active params: flagship vision & translation at 4B speed on RTX 3090/4090." },
        { "hy-mt3-30b-a3b-q4_k_m", "Hy-MT3 30B-A3B (MoE)", "hy-mt3-30b-a3b", R::TranslatorOnly, true, false,
          "Flagship MT", "24 GB VRAM (+2B VLM)", "tencent/Hy-MT3-30B-A3B-GGUF",
          "Hy-MT3-30B-A3B-Q4_K_M.gguf", "", 18599ULL * kMB, 19.5f, 5, 4,
          "Top-ranked open translation MoE (3B active params); beats flagship cloud models offline." },
        { "qwen3.8-27b-q4_k_m", "Qwen3.8 27B", "qwen3.8-27b", R::VisionAndTranslate, false, false,
          "Max Bilingual", "24 GB VRAM", "unsloth/Qwen3.8-27B-GGUF",
          "Qwen3.8-27B-UD-Q4_K_M.gguf", "mmproj-F16.gguf", (15797ULL + 885ULL) * kMB, 18.5f, 5, 3,
          "Frontier dense 27B EN<->ZH precision & dense-document OCR for 24 GB GPUs." },
        { "qwen3-asr-1.7b-q8_0", "Qwen3-ASR 1.7B", "qwen3-asr-1.7b", R::SpeechRecognition, false, true,
          "Best Speech", "2-3 GB VRAM (On-Demand)", "ggml-org/Qwen3-ASR-1.7B-GGUF",
          "Qwen3-ASR-1.7B-Q8_0.gguf", "mmproj-Qwen3-ASR-1.7B-Q8_0.gguf", (2065ULL + 339ULL) * kMB, 2.6f, 5, 5,
          "SOTA 30-language & 22-dialect Live Caption speech model; lazy-loaded on demand and unloaded to 0 MB when closed." },
        { "qwen3-asr-0.6b-q8_0", "Qwen3-ASR 0.6B", "qwen3-asr-0.6b", R::SpeechRecognition, false, false,
          "Light Speech", "1 GB VRAM / CPU (On-Demand)", "ggml-org/Qwen3-ASR-0.6B-GGUF",
          "Qwen3-ASR-0.6B-Q8_0.gguf", "mmproj-Qwen3-ASR-0.6B-Q8_0.gguf", (768ULL + 205ULL) * kMB, 1.1f, 4, 5,
          "Featherweight <1 GB Live Caption speech model for fast real-time subtitles on laptops and CPUs." },
        { "gemma-4-e2b-q4_0", "Gemma 4 E2B (Vision+Audio)", "gemma-4-e2b", R::VisionAndTranslate, false, false,
          "Omni Light", "4 GB VRAM", "ggml-org/gemma-4-E2B-it-GGUF",
          "gemma-4-E2B-it-Q4_0.gguf", "mmproj-gemma-4-E2B-it-Q8_0.gguf", (2710ULL + 532ULL) * kMB, 3.6f, 4, 5,
          "All-in-one Vision OCR + Audio Live Caption + 140-language translator in a single 3.2 GB model." },
        { "kokoro-82m", "Kokoro 82M (EN)", "kokoro-82m", R::TextToSpeech, false, true,
          "Best English", "~0.4 GB RAM/VRAM (On-Demand)", "ggml-org/Kokoro-82M-GGUF",
          "Kokoro-82M-F32.gguf", "mmproj-Kokoro-82M-F16.gguf", (60ULL + 199ULL) * kMB, 0.4f, 5, 5,
          "Studio-grade natural US/UK English voice (68ms GPU / 362ms CPU); lazy-loaded on demand & unloaded to 0 MB when idle. Non-English auto-falls back to OS voice." },
        { "lfm3-audio-2b-q4_k_m", "LFM3-Audio 2B (19 Langs)", "lfm3-audio-2b", R::TextToSpeech, false, true,
          "Best Multilingual", "~1.6 GB VRAM / 2 GB RAM (On-Demand)", "LiquidAI/LFM3-Audio-2B-GGUF",
          "LFM3-Audio-2B-Q4_K_M.gguf", "mmproj-LFM3-Audio-2B-Q4_K_M.gguf", (1049ULL + 164ULL) * kMB, 1.6f, 5, 4,
          "High-fidelity 19-language streaming neural voice (EN, ZH, JA, KO, FR, DE, ES, TR, AR & more; ~35ms GPU / ~155ms CPU TTFA); auto-unloads to 0 MB when idle." },
        { "tiny-voca-4.5m", "Tiny-Voca 4.5M (CPU)", "tiny-voca", R::TextToSpeech, false, false,
          "Ultra-Light", "~200 MB RAM · 0 VRAM CPU (On-Demand)", "ggml-org/tiny-voca-GGUF",
          "tiny-voca-F32.gguf", "mmproj-tiny-voca-F32.gguf", 25ULL * kMB, 0.0f, 3, 5,
          "Featherweight 25 MB pure-CPU English TTS (31ms latency, 0 MB VRAM) for low-spec laptops and instant offline pronunciation." }
    };
    return kCatalog;
}

const OfficialModelSpec* findOfficialModelById(const std::string& id) {
    for (const auto& s : getOfficialModelCatalog()) if (s.id == id) return &s;
    return nullptr;
}

bool parseHfRepoTreeJson(const std::string& treeJson,
                         const std::string& repoId,
                         const std::string& quantHint,
                         MarketRepoInspect& out) {
    JsonValue arr;
    if (!JsonValue::parse(treeJson, arr) || !arr.isArray()) {
        out.error = "Invalid file list response from Hugging Face";
        return false;
    }

    out.repoId = repoId;
    out.modelFiles.clear();
    out.mmprojFiles.clear();
    out.defaultModelIdx = -1;
    out.defaultMmprojIdx = -1;
    out.suggestedDedicatedMt = isDedicatedMtModelName(repoId);

    for (const auto& item : arr.asArray()) {
        if (!item.isObject() || item.get("type").asString() != "file") continue;
        std::string path = item.get("path").asString();
        std::string low = toLowerAscii(path);
        if (low.size() < 6 || low.compare(low.size() - 5, 5, ".gguf") != 0) continue;
        if (isAuxiliaryGguf(path) || isMultiShardFilename(path)) continue;

        uint64_t sz = parseJsonU64(item.get("size"));
        if (sz == 0 && item.get("lfs").isObject()) sz = parseJsonU64(item.get("lfs").get("size"));

        MarketFileOption opt{ path, extractQuantLabel(path), sz };
        if (toLowerAscii(extractFileName(path)).find("mmproj") != std::string::npos) {
            out.mmprojFiles.push_back(std::move(opt));
        } else {
            out.modelFiles.push_back(std::move(opt));
        }
    }

    std::sort(out.modelFiles.begin(), out.modelFiles.end(), [&](const MarketFileOption& a, const MarketFileOption& b) {
        int sa = scoreQuantDefault(a.quantLabel, quantHint);
        int sb = scoreQuantDefault(b.quantLabel, quantHint);
        return (sa != sb) ? (sa > sb) : (a.sizeBytes < b.sizeBytes);
    });
    std::sort(out.mmprojFiles.begin(), out.mmprojFiles.end(), [](const MarketFileOption& a, const MarketFileOption& b) {
        int sa = scoreMmprojDefault(a.filename);
        int sb = scoreMmprojDefault(b.filename);
        return (sa != sb) ? (sa > sb) : (a.sizeBytes < b.sizeBytes);
    });

    if (!out.modelFiles.empty()) out.defaultModelIdx = 0;
    if (!out.mmprojFiles.empty()) out.defaultMmprojIdx = 0;
    out.ok = !out.modelFiles.empty();
    if (!out.ok) out.error = "No single-file .gguf models found in repository";
    return out.ok;
}

bool ModelManager::searchMarketRepos(const std::string& query,
                                     const std::string& hfBaseUrl,
                                     const std::string& hfToken,
                                     std::vector<MarketSearchHit>& outHits,
                                     std::string& outError,
                                     const std::atomic<bool>* cancelFlag) {
    outHits.clear();
    std::string q = trimAscii(query);
    if (q.empty()) {
        outError = "Enter a Hugging Face repo ID (e.g. unsloth/Qwen3.5-9B-GGUF) or search keyword";
        return false;
    }

    std::string url = normalizeHfBase(hfBaseUrl) + "/api/models?search=" + urlEncodeComponent(q) +
                      "&filter=gguf&sort=downloads&direction=-1&limit=10";
    HttpResponse r = httpGet(url, hfToken, 12000, cancelFlag);
    if (!r.ok()) {
        outError = r.error.empty() ? ("HTTP " + std::to_string(r.statusCode)) : r.error;
        return false;
    }

    JsonValue arr;
    if (!JsonValue::parse(r.body, arr) || !arr.isArray()) {
        outError = "Unexpected search response from Hugging Face";
        return false;
    }

    for (const auto& it : arr.asArray()) {
        if (!it.isObject()) continue;
        MarketSearchHit hit;
        hit.repoId = it.get("id").asString();
        if (hit.repoId.empty()) continue;
        hit.downloads = parseJsonU64(it.get("downloads"));
        hit.gated = parseGatedField(it.get("gated"));
        outHits.push_back(std::move(hit));
    }
    if (outHits.empty()) {
        outError = "No GGUF models matched '" + q + "'";
        return false;
    }
    return true;
}

MarketRepoInspect ModelManager::inspectMarketRepo(const std::string& repoId,
                                                  const std::string& quantHint,
                                                  const std::string& hfBaseUrl,
                                                  const std::string& hfToken,
                                                  const std::atomic<bool>* cancelFlag) {
    MarketRepoInspect res;
    res.repoId = trimAscii(repoId);
    if (res.repoId.empty() || res.repoId.find('/') == std::string::npos) {
        res.error = "Invalid repository ID (expected owner/repo)";
        return res;
    }

    std::string base = normalizeHfBase(hfBaseUrl);
    std::string encRepo = urlEncodePathPreserveSlashes(res.repoId);
    HttpResponse infoResp = httpGet(base + "/api/models/" + encRepo, hfToken, 12000, cancelFlag);
    if (!infoResp.ok()) {
        res.error = (infoResp.statusCode == 404)
            ? ("Repository not found: " + res.repoId)
            : (infoResp.error.empty() ? ("HTTP " + std::to_string(infoResp.statusCode)) : infoResp.error);
        return res;
    }

    JsonValue infoJson;
    if (JsonValue::parse(infoResp.body, infoJson) && infoJson.isObject()) {
        res.downloads = parseJsonU64(infoJson.get("downloads"));
        res.gated = parseGatedField(infoJson.get("gated"));
    }

    HttpResponse treeResp = httpGet(base + "/api/models/" + encRepo + "/tree/main", hfToken, 12000, cancelFlag);
    if (!treeResp.ok()) {
        res.error = treeResp.error.empty() ? ("HTTP " + std::to_string(treeResp.statusCode)) : treeResp.error;
        return res;
    }

    parseHfRepoTreeJson(treeResp.body, res.repoId, quantHint, res);
    if (res.gated && hfToken.empty() && !res.ok) {
        res.error = "Repository is gated (set hf_token in config.json)";
    }
    return res;
}

} // namespace hoverdict
