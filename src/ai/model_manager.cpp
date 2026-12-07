#include "ai/model_manager.h"
#include "ai/http_client.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace hoverdict {

namespace {

uint64_t getFileSize64W(const std::wstring& path) {
    if (path.empty()) return 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    LARGE_INTEGER li{};
    li.LowPart = fad.nFileSizeLow;
    li.HighPart = static_cast<LONG>(fad.nFileSizeHigh);
    return li.QuadPart > 0 ? static_cast<uint64_t>(li.QuadPart) : 0;
}

bool fileExistsW(const std::wstring& path) {
    if (path.empty()) return false;
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool dirExistsW(const std::wstring& path) {
    if (path.empty()) return false;
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

void ensureDirRecursiveW(const std::wstring& dirPath) {
    if (dirPath.empty() || dirExistsW(dirPath)) return;
    size_t pos = 0;
    while ((pos = dirPath.find_first_of(L"\\/", pos + 1)) != std::wstring::npos) {
        std::wstring sub = dirPath.substr(0, pos);
        if (sub.size() >= 2 && sub.back() != L':') {
            CreateDirectoryW(sub.c_str(), nullptr);
        }
    }
    CreateDirectoryW(dirPath.c_str(), nullptr);
}

std::string normalizePathForCompare(const std::string& p) {
    std::string out = toLowerAscii(trimAscii(p));
    for (char& c : out) {
        if (c == '\\') c = '/';
    }
    return out;
}

std::string extractFileName(const std::string& path) {
    size_t pos = path.find_last_of("\\/");
    return (pos == std::string::npos) ? path : path.substr(pos + 1);
}

std::string stripExtension(const std::string& filename) {
    size_t dot = filename.find_last_of('.');
    return (dot == std::string::npos) ? filename : filename.substr(0, dot);
}

std::string normalizeHfBase(const std::string& hfBaseUrl) {
    std::string b = trimAscii(hfBaseUrl);
    if (b.empty()) b = "https://huggingface.co";
    while (!b.empty() && b.back() == '/') b.pop_back();
    if (b.rfind("http://", 0) != 0 && b.rfind("https://", 0) != 0) {
        b = "https://" + b;
    }
    return b;
}

std::string urlEncodeComponent(const std::string& s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out += "%20";
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

std::string urlEncodePathPreserveSlashes(const std::string& path) {
    std::string out;
    size_t start = 0;
    while (start <= path.size()) {
        size_t slash = path.find('/', start);
        std::string seg = (slash == std::string::npos) ? path.substr(start) : path.substr(start, slash - start);
        if (!out.empty()) out.push_back('/');
        out += urlEncodeComponent(seg);
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return out;
}

std::string extractQuantLabel(const std::string& filename) {
    std::string base = stripExtension(extractFileName(filename));
    std::string low = toLowerAscii(base);

    // Match common GGUF quant tokens from most specific to general
    static const char* kTokens[] = {
        "UD-Q8_K_XL", "UD-Q6_K_XL", "UD-Q5_K_XL", "UD-Q4_K_XL", "UD-Q4_K_M", "UD-Q4_K_S",
        "UD-Q3_K_XL", "UD-Q2_K_XL", "UD-IQ4_XS", "UD-IQ4_NL",
        "Q8_0", "Q6_K_L", "Q6_K", "Q5_K_M", "Q5_K_S", "Q5_0",
        "Q4_K_M", "Q4_K_S", "Q4_K_L", "Q4_0", "Q3_K_L", "Q3_K_M", "Q3_K_S",
        "Q2_K", "IQ4_XS", "IQ4_NL", "IQ3_XXS", "IQ3_M", "IQ2_XXS", "IQ2_XS", "IQ2_M", "IQ2",
        "BF16", "F16", "F32"
    };
    for (const char* tok : kTokens) {
        std::string tLow = toLowerAscii(tok);
        if (low.find(tLow) != std::string::npos) {
            return tok;
        }
    }
    // Fallback to text after last hyphen
    size_t dash = base.find_last_of('-');
    if (dash != std::string::npos && dash + 1 < base.size()) {
        return base.substr(dash + 1);
    }
    return base;
}

int scoreQuantDefault(const std::string& quantLabel, const std::string& quantHint) {
    std::string q = toLowerAscii(quantLabel);
    if (!quantHint.empty()) {
        std::string h = toLowerAscii(quantHint);
        if (q == h) return 1000;
        if (q.find(h) != std::string::npos) return 800;
    }
    if (q == "q4_k_m") return 500;
    if (q == "ud-q4_k_m") return 495;
    if (q == "ud-q4_k_xl") return 480;
    if (q == "q4_k_s") return 460;
    if (q == "iq4_xs" || q == "ud-iq4_xs") return 440;
    if (q == "q5_k_m") return 420;
    if (q == "q6_k") return 400;
    if (q == "q8_0") return 350;
    if (q == "iq2") return 280;
    if (q == "bf16" || q == "f16") return 100;
    return 200;
}

int scoreMmprojDefault(const std::string& filename) {
    std::string low = toLowerAscii(filename);
    if (low == "mmproj-f16.gguf") return 500;
    if (low.find("f16") != std::string::npos) return 480;
    if (low == "mmproj-bf16.gguf") return 460;
    if (low.find("bf16") != std::string::npos) return 440;
    if (low.find("q8_0") != std::string::npos) return 420;
    if (low.find("f32") != std::string::npos) return 200;
    return 300;
}

bool isMultiShardFilename(const std::string& filename) {
    std::string low = toLowerAscii(filename);
    return low.find("-00001-of-") != std::string::npos ||
           low.find("-00002-of-") != std::string::npos ||
           low.find("-00003-of-") != std::string::npos ||
           low.find("-00004-of-") != std::string::npos;
}

bool isAuxiliaryGguf(const std::string& filename) {
    std::string low = toLowerAscii(extractFileName(filename));
    return low.rfind("mtp-", 0) == 0 ||
           low.rfind("imatrix", 0) == 0 ||
           low.find("draft") != std::string::npos;
}

std::string prettifyRepoDisplayName(const std::string& repoId, const std::string& quantLabel) {
    size_t slash = repoId.find('/');
    std::string name = (slash == std::string::npos) ? repoId : repoId.substr(slash + 1);
    // Strip trailing -GGUF / -gguf
    std::string low = toLowerAscii(name);
    if (low.size() > 5 && low.compare(low.size() - 5, 5, "-gguf") == 0) {
        name.resize(name.size() - 5);
    }
    if (!quantLabel.empty() && toLowerAscii(name).find(toLowerAscii(quantLabel)) == std::string::npos) {
        name += " (" + quantLabel + ")";
    }
    return name;
}

} // namespace

std::string formatBytesHuman(uint64_t bytes) {
    char buf[48]{};
    const double d = static_cast<double>(bytes);
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        snprintf(buf, sizeof(buf), "%.2f GB", d / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        snprintf(buf, sizeof(buf), "%.0f MB", d / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        snprintf(buf, sizeof(buf), "%.1f KB", d / 1024.0);
    } else {
        snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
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
        } else {
            if (!out.empty() && !prevDash) {
                out.push_back('-');
                prevDash = true;
            }
        }
    }
    while (!out.empty() && (out.back() == '-' || out.back() == '.')) out.pop_back();
    if (out.empty()) out = "custom-model";
    if (out.size() > 64) out.resize(64);
    return out;
}

bool isDedicatedMtModelName(const std::string& nameOrRepo) {
    std::string low = toLowerAscii(nameOrRepo);
    return low.find("hy-mt") != std::string::npos ||
           low.find("hunyuan-mt") != std::string::npos ||
           low.find("translategemma") != std::string::npos ||
           low.find("qwen-mt") != std::string::npos;
}

void parseMarketInput(const std::string& rawInput, std::string& outRepoOrQuery, std::string& outQuantHint) {
    outRepoOrQuery.clear();
    outQuantHint.clear();
    std::string s = trimAscii(rawInput);
    if (s.empty()) return;

    // Strip Hugging Face or mirror URL prefixes
    auto stripPrefix = [&](const char* prefix) {
        std::string low = toLowerAscii(s);
        size_t len = std::char_traits<char>::length(prefix);
        if (low.rfind(prefix, 0) == 0) {
            s = s.substr(len);
        }
    };
    stripPrefix("https://huggingface.co/");
    stripPrefix("http://huggingface.co/");
    stripPrefix("huggingface.co/");
    stripPrefix("https://hf-mirror.com/");
    stripPrefix("http://hf-mirror.com/");
    stripPrefix("hf-mirror.com/");

    // Strip query params and trailing slash or /tree/main or /blob/main
    size_t qpos = s.find('?');
    if (qpos != std::string::npos) s.resize(qpos);
    size_t hpos = s.find('#');
    if (hpos != std::string::npos) s.resize(hpos);
    while (!s.empty() && s.back() == '/') s.pop_back();

    // Extract optional ":quant" suffix (only if after any slash)
    size_t colon = s.rfind(':');
    size_t slash = s.find('/');
    if (colon != std::string::npos && (slash == std::string::npos || colon > slash)) {
        outQuantHint = trimAscii(s.substr(colon + 1));
        s = trimAscii(s.substr(0, colon));
    }

    // If URL had extra path segments like owner/repo/tree/main, keep owner/repo
    if (slash != std::string::npos) {
        size_t slash2 = s.find('/', slash + 1);
        if (slash2 != std::string::npos) {
            s.resize(slash2);
        }
    }

    outRepoOrQuery = s;
}

const std::vector<OfficialModelSpec>& getOfficialModelCatalog() {
    static const uint64_t kMB = 1024ULL * 1024ULL;
    static const std::vector<OfficialModelSpec> kCatalog = {
        // Top-of-fold Pareto Champions: Best All-in-One VLM + Best Dedicated Translator side-by-side!
        {
            "qwen3.5-9b-q4_k_m",
            "Qwen3.5 9B",
            "qwen3.5-9b",
            ModelRole::VisionAndTranslate,
            false,
            true,
            "Recommended",
            "8-12 GB VRAM",
            "unsloth/Qwen3.5-9B-GGUF",
            "Qwen3.5-9B-Q4_K_M.gguf",
            "mmproj-F16.gguf",
            (5417ULL + 876ULL) * kMB,
            7.5f,
            5,
            4,
            "Pareto all-in-one champion: fluent EN<->ZH translation + crisp visual OCR in one model."
        },
        {
            "hy-mt3-7b-q4_k_m",
            "Hy-MT3 7B",
            "hy-mt3-7b",
            ModelRole::TranslatorOnly,
            true,
            true,
            "Best Translator",
            "6-8 GB VRAM (+VLM)",
            "tencent/Hy-MT3-7B-GGUF",
            "Hy-MT3-7B-Q4_K_M.gguf",
            "",
            4907ULL * kMB,
            5.8f,
            5,
            5,
            "SOTA 102-language translator with exact [[highlight]] support; pairs great with Qwen3-VL 4B."
        },
        {
            "qwen3-vl-4b",
            "Qwen3-VL 4B",
            "qwen3-vl-4b",
            ModelRole::VisionAndTranslate,
            false,
            false,
            "Fast Vision",
            "4-6 GB VRAM",
            "Qwen/Qwen3-VL-4B-Instruct-GGUF",
            "Qwen3VL-4B-Instruct-Q4_K_M.gguf",
            "mmproj-Qwen3VL-4B-Instruct-F16.gguf",
            (2382ULL + 797ULL) * kMB,
            4.0f,
            3,
            5,
            "Proven ultra-accurate word/sentence detector; ideal Vision front-end paired with Hy-MT3."
        },
        {
            "hy-mt3-1.8b-q4_k_m",
            "Hy-MT3 1.8B",
            "hy-mt3-1.8b",
            ModelRole::TranslatorOnly,
            true,
            true,
            "Ultra-Light MT",
            "2 GB VRAM (+VLM)",
            "tencent/Hy-MT3-1.8B-GGUF",
            "Hy-MT3-1.8B-Q4_K_M.gguf",
            "",
            1286ULL * kMB,
            1.8f,
            4,
            5,
            "Beats commercial translation APIs in just 1.3 GB! Effortless low-VRAM Split upgrade."
        },
        {
            "qwen3.5-4b-q4_k_m",
            "Qwen3.5 4B",
            "qwen3.5-4b",
            ModelRole::VisionAndTranslate,
            false,
            false,
            "Balanced Light",
            "6 GB+ VRAM",
            "unsloth/Qwen3.5-4B-GGUF",
            "Qwen3.5-4B-Q4_K_M.gguf",
            "mmproj-F16.gguf",
            (2614ULL + 641ULL) * kMB,
            4.2f,
            4,
            5,
            "Next-gen native VLM upgrade over Qwen3-VL 4B with smoother translation at ~4 GB VRAM."
        },
        {
            "qwen3-14b-q4_k_m",
            "Qwen3 14B",
            "qwen3-14b",
            ModelRole::TranslatorOnly,
            false,
            false,
            "Deep Context",
            "10-12 GB VRAM (+VLM)",
            "unsloth/Qwen3-14B-GGUF",
            "Qwen3-14B-Q4_K_M.gguf",
            "",
            8585ULL * kMB,
            10.0f,
            5,
            3,
            "Generalist 14B bilingual LLM for idiomatic nuance, slang, and rich contextual notes."
        },
        {
            "gemma-4-12b-q4_k_m",
            "Gemma 4 12B",
            "gemma-4-12b",
            ModelRole::VisionAndTranslate,
            false,
            false,
            "High Quality",
            "10-12 GB VRAM",
            "unsloth/gemma-4-12b-it-GGUF",
            "gemma-4-12b-it-Q4_K_M.gguf",
            "mmproj-F16.gguf",
            (6792ULL + 167ULL) * kMB,
            8.5f,
            5,
            3,
            "Tiny 167 MB vision tower with strong UI/handwriting reading and natural phrasing."
        },
        {
            "qwen3.5-2b-q4_k_m",
            "Qwen3.5 2B",
            "qwen3.5-2b",
            ModelRole::VisionAndTranslate,
            false,
            false,
            "Ultra-Light",
            "4 GB VRAM / CPU",
            "unsloth/Qwen3.5-2B-GGUF",
            "Qwen3.5-2B-Q4_K_M.gguf",
            "mmproj-F16.gguf",
            (1222ULL + 637ULL) * kMB,
            2.6f,
            3,
            5,
            "Smallest native VLM for 4 GB laptops or featherweight Vision detection in Split mode."
        },
        {
            "gemma-4-26b-a4b-q4_k_m",
            "Gemma 4 26B-A4B (MoE)",
            "gemma-4-26b-a4b",
            ModelRole::VisionAndTranslate,
            false,
            true,
            "Flagship MoE",
            "24 GB VRAM",
            "unsloth/gemma-4-26B-A4B-it-GGUF",
            "gemma-4-26B-A4B-it-UD-Q4_K_M.gguf",
            "mmproj-F16.gguf",
            (16162ULL + 1138ULL) * kMB,
            19.0f,
            5,
            4,
            "26B MoE with 4B active params: flagship vision & translation at 4B speed on RTX 3090/4090."
        },
        {
            "hy-mt3-30b-a3b-q4_k_m",
            "Hy-MT3 30B-A3B (MoE)",
            "hy-mt3-30b-a3b",
            ModelRole::TranslatorOnly,
            true,
            false,
            "Flagship MT",
            "24 GB VRAM (+2B VLM)",
            "tencent/Hy-MT3-30B-A3B-GGUF",
            "Hy-MT3-30B-A3B-Q4_K_M.gguf",
            "",
            18599ULL * kMB,
            19.5f,
            5,
            4,
            "Top-ranked open translation MoE (3B active params); beats flagship cloud models offline."
        },
        {
            "qwen3.8-27b-q4_k_m",
            "Qwen3.8 27B",
            "qwen3.8-27b",
            ModelRole::VisionAndTranslate,
            false,
            false,
            "Max Bilingual",
            "24 GB VRAM",
            "unsloth/Qwen3.8-27B-GGUF",
            "Qwen3.8-27B-UD-Q4_K_M.gguf",
            "mmproj-F16.gguf",
            (15797ULL + 885ULL) * kMB,
            18.5f,
            5,
            3,
            "Frontier dense 27B EN<->ZH precision & dense-document OCR for 24 GB GPUs."
        }
    };
    return kCatalog;
}

const OfficialModelSpec* findOfficialModelById(const std::string& id) {
    for (const auto& s : getOfficialModelCatalog()) {
        if (s.id == id) return &s;
    }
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
        if (!item.isObject()) continue;
        std::string type = item.get("type").asString();
        if (type != "file") continue;
        std::string path = item.get("path").asString();
        std::string low = toLowerAscii(path);
        if (low.size() < 6 || low.compare(low.size() - 5, 5, ".gguf") != 0) continue;
        if (isAuxiliaryGguf(path)) continue;
        if (isMultiShardFilename(path)) continue; // Single-file GGUFs only for clean managed runtime

        uint64_t sz = static_cast<uint64_t>(std::max(0.0, item.get("size").asDouble(0.0)));
        if (sz == 0 && item.has("lfs") && item.get("lfs").isObject()) {
            sz = static_cast<uint64_t>(std::max(0.0, item.get("lfs").get("size").asDouble(0.0)));
        }

        MarketFileOption opt;
        opt.filename = path;
        opt.sizeBytes = sz;
        opt.quantLabel = extractQuantLabel(path);

        std::string fnameLow = toLowerAscii(extractFileName(path));
        if (fnameLow.find("mmproj") != std::string::npos) {
            opt.isMmproj = true;
            out.mmprojFiles.push_back(std::move(opt));
        } else {
            opt.isMmproj = false;
            out.modelFiles.push_back(std::move(opt));
        }
    }

    // Sort model files by preferred quant score descending, then size ascending
    std::sort(out.modelFiles.begin(), out.modelFiles.end(), [&](const MarketFileOption& a, const MarketFileOption& b) {
        int sa = scoreQuantDefault(a.quantLabel, quantHint);
        int sb = scoreQuantDefault(b.quantLabel, quantHint);
        if (sa != sb) return sa > sb;
        return a.sizeBytes < b.sizeBytes;
    });

    std::sort(out.mmprojFiles.begin(), out.mmprojFiles.end(), [](const MarketFileOption& a, const MarketFileOption& b) {
        int sa = scoreMmprojDefault(a.filename);
        int sb = scoreMmprojDefault(b.filename);
        if (sa != sb) return sa > sb;
        return a.sizeBytes < b.sizeBytes;
    });

    if (!out.modelFiles.empty()) out.defaultModelIdx = 0;
    if (!out.mmprojFiles.empty()) out.defaultMmprojIdx = 0;

    out.ok = !out.modelFiles.empty();
    if (!out.ok) {
        out.error = "No single-file .gguf models found in repository";
    }
    return out.ok;
}

ModelManager::ModelManager(std::wstring modelsDir)
    : modelsDirOverride_(std::move(modelsDir)) {}

ModelManager::~ModelManager() {
    cancelDownload();
}

std::wstring ModelManager::modelsDir() const {
    if (!modelsDirOverride_.empty()) return modelsDirOverride_;
    return utf8ToWide(getExeDirUtf8()) + L"\\models";
}

std::string ModelManager::modelsDirUtf8() const {
    return wideToUtf8(modelsDir());
}

std::wstring ModelManager::manualRegistryPath() const {
    return modelsDir() + L"\\manual_models.json";
}

std::string ModelManager::toStoredPathUtf8(const std::wstring& absPath) const {
    std::string absUtf8 = wideToUtf8(absPath);
    if (!modelsDirOverride_.empty()) return absUtf8;

    std::string exeDir = getExeDirUtf8();
    std::string lowAbs = normalizePathForCompare(absUtf8);
    std::string lowBase = normalizePathForCompare(exeDir);
    if (!lowBase.empty() && lowBase.back() != '/') lowBase.push_back('/');
    if (lowAbs.rfind(lowBase, 0) == 0) {
        std::string rel = absUtf8.substr(lowBase.size());
        for (char& c : rel) {
            if (c == '\\') c = '/';
        }
        return rel;
    }
    return absUtf8;
}

bool ModelManager::writeModelManifest(const std::wstring& folderW, const InstalledModel& m) const {
    ensureDirRecursiveW(folderW);
    JsonValue obj = JsonValue::object();
    obj["id"] = m.id;
    obj["display_name"] = m.displayName;
    obj["alias"] = m.alias;
    obj["role"] = (m.role == ModelRole::TranslatorOnly) ? "translator" : "vlm";
    obj["is_dedicated_mt"] = m.isDedicatedMt;
    obj["source"] = m.source;
    obj["hf_repo"] = m.hfRepo;
    obj["model_file"] = extractFileName(m.modelPath);
    obj["mmproj_file"] = m.mmprojPath.empty() ? "" : extractFileName(m.mmprojPath);

    std::ofstream f(folderW + L"\\model.json", std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    std::string text = obj.dump(2) + "\n";
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    return f.good();
}

bool ModelManager::readModelManifest(const std::wstring& manifestPath, InstalledModel& out) const {
    std::ifstream f(manifestPath, std::ios::binary);
    if (!f.is_open()) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    JsonValue obj;
    if (!JsonValue::parse(ss.str(), obj) || !obj.isObject()) return false;

    std::wstring folderW = manifestPath;
    size_t slash = folderW.find_last_of(L"\\/");
    if (slash != std::wstring::npos) folderW.resize(slash);

    std::string modelFile = obj.get("model_file").asString();
    std::string mmprojFile = obj.get("mmproj_file").asString();
    if (modelFile.empty()) return false;

    std::wstring modelAbs = folderW + L"\\" + utf8ToWide(modelFile);
    if (!fileExistsW(modelAbs)) return false;

    std::wstring mmprojAbs;
    if (!mmprojFile.empty()) {
        mmprojAbs = folderW + L"\\" + utf8ToWide(mmprojFile);
        if (!fileExistsW(mmprojAbs)) mmprojAbs.clear();
    }

    out.id = obj.get("id").asStringOr(sanitizeModelSlug(wideToUtf8(folderW)));
    out.displayName = obj.get("display_name").asStringOr(out.id);
    out.alias = obj.get("alias").asStringOr(out.id);
    std::string roleStr = toLowerAscii(obj.get("role").asStringOr("vlm"));
    out.role = (roleStr == "translator" || mmprojAbs.empty()) ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate;
    if (roleStr == "vlm" && !mmprojAbs.empty()) out.role = ModelRole::VisionAndTranslate;
    out.isDedicatedMt = obj.get("is_dedicated_mt").asBool(isDedicatedMtModelName(out.displayName + " " + out.hfRepo));
    out.source = obj.get("source").asStringOr("market");
    out.hfRepo = obj.get("hf_repo").asString();
    out.modelPath = toStoredPathUtf8(modelAbs);
    out.mmprojPath = mmprojAbs.empty() ? "" : toStoredPathUtf8(mmprojAbs);
    out.folderPath = toStoredPathUtf8(folderW);
    out.modelBytes = getFileSize64W(modelAbs);
    out.mmprojBytes = mmprojAbs.empty() ? 0 : getFileSize64W(mmprojAbs);
    out.totalBytes = out.modelBytes + out.mmprojBytes;
    out.isManagedLocal = true;
    return true;
}

std::vector<InstalledModel> ModelManager::loadManualRegistry() const {
    std::vector<InstalledModel> list;
    std::ifstream f(manualRegistryPath(), std::ios::binary);
    if (!f.is_open()) return list;
    std::ostringstream ss;
    ss << f.rdbuf();
    JsonValue root;
    if (!JsonValue::parse(ss.str(), root) || !root.isArray()) return list;

    for (const auto& item : root.asArray()) {
        if (!item.isObject()) continue;
        InstalledModel m;
        m.id = item.get("id").asString();
        m.displayName = item.get("display_name").asString();
        m.alias = item.get("alias").asStringOr(m.id);
        std::string roleStr = toLowerAscii(item.get("role").asStringOr("translator"));
        m.role = (roleStr == "vlm") ? ModelRole::VisionAndTranslate : ModelRole::TranslatorOnly;
        m.isDedicatedMt = item.get("is_dedicated_mt").asBool(false);
        m.source = "manual";
        m.modelPath = item.get("model_path").asString();
        m.mmprojPath = item.get("mmproj_path").asString();
        m.isManagedLocal = false;

        std::wstring mAbs = resolvePathW(m.modelPath);
        if (m.id.empty() || !fileExistsW(mAbs)) continue;
        m.modelBytes = getFileSize64W(mAbs);
        if (!m.mmprojPath.empty()) {
            std::wstring pAbs = resolvePathW(m.mmprojPath);
            if (fileExistsW(pAbs)) {
                m.mmprojBytes = getFileSize64W(pAbs);
            } else {
                m.mmprojPath.clear();
            }
        }
        m.totalBytes = m.modelBytes + m.mmprojBytes;
        if (m.mmprojPath.empty() && m.role == ModelRole::VisionAndTranslate) {
            m.role = ModelRole::TranslatorOnly;
        }
        list.push_back(std::move(m));
    }
    return list;
}

bool ModelManager::saveManualRegistry(const std::vector<InstalledModel>& items) const {
    ensureDirRecursiveW(modelsDir());
    JsonValue arr = JsonValue::array();
    for (const auto& m : items) {
        JsonValue o = JsonValue::object();
        o["id"] = m.id;
        o["display_name"] = m.displayName;
        o["alias"] = m.alias;
        o["role"] = (m.role == ModelRole::VisionAndTranslate) ? "vlm" : "translator";
        o["is_dedicated_mt"] = m.isDedicatedMt;
        o["model_path"] = m.modelPath;
        o["mmproj_path"] = m.mmprojPath;
        arr.push_back(std::move(o));
    }
    std::ofstream f(manualRegistryPath(), std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    std::string text = arr.dump(2) + "\n";
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    return f.good();
}

std::vector<InstalledModel> ModelManager::scanInstalledModels() const {
    std::vector<InstalledModel> result;
    std::wstring baseDir = modelsDir();

    auto hasId = [&](const std::string& id) {
        for (const auto& m : result) {
            if (m.id == id) return true;
        }
        return false;
    };

    // 1) Scan managed subfolders models/<id>/
    if (dirExistsW(baseDir)) {
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((baseDir + L"\\*").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            std::vector<std::wstring> flatModels;
            std::vector<std::wstring> flatMmprojs;

            do {
                std::wstring name = fd.cFileName;
                if (name == L"." || name == L"..") continue;
                std::wstring full = baseDir + L"\\" + name;

                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    std::wstring manifest = full + L"\\model.json";
                    InstalledModel m;
                    if (fileExistsW(manifest) && readModelManifest(manifest, m)) {
                        if (!hasId(m.id)) result.push_back(std::move(m));
                    } else {
                        // Unmanifested subfolder with .gguf files: discover automatically
                        WIN32_FIND_DATAW sfd{};
                        HANDLE hs = FindFirstFileW((full + L"\\*.gguf").c_str(), &sfd);
                        if (hs != INVALID_HANDLE_VALUE) {
                            std::wstring mainG, mmG;
                            do {
                                if (sfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                                std::string fn = toLowerAscii(wideToUtf8(sfd.cFileName));
                                if (fn.find("mmproj") != std::string::npos) {
                                    if (mmG.empty()) mmG = full + L"\\" + sfd.cFileName;
                                } else {
                                    if (mainG.empty()) mainG = full + L"\\" + sfd.cFileName;
                                }
                            } while (FindNextFileW(hs, &sfd));
                            FindClose(hs);

                            if (!mainG.empty()) {
                                InstalledModel dm;
                                dm.id = sanitizeModelSlug(wideToUtf8(name));
                                dm.displayName = wideToUtf8(name);
                                dm.alias = dm.id;
                                dm.role = mmG.empty() ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate;
                                dm.isDedicatedMt = isDedicatedMtModelName(dm.displayName);
                                dm.source = "bundled";
                                dm.modelPath = toStoredPathUtf8(mainG);
                                dm.mmprojPath = mmG.empty() ? "" : toStoredPathUtf8(mmG);
                                dm.folderPath = toStoredPathUtf8(full);
                                dm.modelBytes = getFileSize64W(mainG);
                                dm.mmprojBytes = mmG.empty() ? 0 : getFileSize64W(mmG);
                                dm.totalBytes = dm.modelBytes + dm.mmprojBytes;
                                dm.isManagedLocal = true;
                                if (!hasId(dm.id)) result.push_back(std::move(dm));
                            }
                        }
                    }
                } else {
                    std::string low = toLowerAscii(wideToUtf8(name));
                    if (low.size() > 5 && low.compare(low.size() - 5, 5, ".gguf") == 0) {
                        if (low.find("mmproj") != std::string::npos) {
                            flatMmprojs.push_back(full);
                        } else {
                            flatModels.push_back(full);
                        }
                    }
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);

            // 2) Recognize legacy/bundled flat GGUF files directly in models/
            //    (e.g. models/Qwen3-VL-4B-Instruct-Q4_K_M.gguf + models/mmproj-F16.gguf)
            for (const auto& mf : flatModels) {
                std::string fname = extractFileName(wideToUtf8(mf));
                std::string low = toLowerAscii(fname);

                InstalledModel m;
                m.source = "bundled";
                m.modelPath = toStoredPathUtf8(mf);
                m.modelBytes = getFileSize64W(mf);
                m.isManagedLocal = true;

                bool looksVlm = (low.find("vl") != std::string::npos ||
                                 low.find("qwen3.5") != std::string::npos ||
                                 low.find("gemma-4") != std::string::npos ||
                                 low.find("gemma4") != std::string::npos ||
                                 low.find("vision") != std::string::npos);

                // Match flat mmproj file if this model is vision-capable
                if (looksVlm && !flatMmprojs.empty()) {
                    std::wstring chosenMm = flatMmprojs[0];
                    // Prefer an mmproj whose name shares a prefix if multiple exist
                    for (const auto& mm : flatMmprojs) {
                        std::string mmLow = toLowerAscii(extractFileName(wideToUtf8(mm)));
                        if (low.find("qwen3-vl-4b") != std::string::npos && mmLow.find("4b") != std::string::npos) {
                            chosenMm = mm;
                            break;
                        }
                    }
                    m.mmprojPath = toStoredPathUtf8(chosenMm);
                    m.mmprojBytes = getFileSize64W(chosenMm);
                }

                // Match against Official Catalog entry if recognizable
                if (low.find("qwen3-vl-4b") != std::string::npos || low.find("qwen3vl-4b") != std::string::npos) {
                    const auto* spec = findOfficialModelById("qwen3-vl-4b");
                    m.id = "qwen3-vl-4b";
                    m.displayName = spec ? spec->displayName : "Qwen3-VL 4B";
                    m.alias = "qwen3-vl-4b";
                    m.hfRepo = spec ? spec->hfRepo : "";
                } else {
                    m.id = sanitizeModelSlug(stripExtension(fname));
                    m.displayName = stripExtension(fname);
                    m.alias = m.id;
                }

                m.role = m.mmprojPath.empty() ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate;
                m.isDedicatedMt = isDedicatedMtModelName(m.displayName);
                m.totalBytes = m.modelBytes + m.mmprojBytes;
                if (!hasId(m.id)) {
                    result.push_back(std::move(m));
                }
            }
        }
    }

    // 3) Append manually registered external GGUF models
    for (auto& mm : loadManualRegistry()) {
        if (!hasId(mm.id)) {
            result.push_back(std::move(mm));
        }
    }

    // Sort: Vision models first, then Translators; alphabetical within group
    std::sort(result.begin(), result.end(), [](const InstalledModel& a, const InstalledModel& b) {
        if (a.role != b.role) return a.role < b.role;
        return toLowerAscii(a.displayName) < toLowerAscii(b.displayName);
    });
    return result;
}

uint64_t ModelManager::totalManagedStorageBytes(const std::vector<InstalledModel>& models) const {
    uint64_t total = 0;
    for (const auto& m : models) {
        total += m.totalBytes;
    }
    return total;
}

std::string ModelManager::matchActiveVisionId(const AppConfig& cfg,
                                              const std::vector<InstalledModel>& installed) const {
    if (!cfg.ai.activeVisionModelId.empty()) {
        for (const auto& m : installed) {
            if (m.id == cfg.ai.activeVisionModelId) return m.id;
        }
    }
    std::string cfgPathNorm = normalizePathForCompare(cfg.ai.managedLlama.modelPath);
    std::string cfgFileNorm = toLowerAscii(extractFileName(cfg.ai.managedLlama.modelPath));
    std::string cfgAliasNorm = toLowerAscii(cfg.ai.model);
    for (const auto& m : installed) {
        if (!cfgPathNorm.empty() && normalizePathForCompare(m.modelPath) == cfgPathNorm) return m.id;
        if (!cfgFileNorm.empty() && toLowerAscii(extractFileName(m.modelPath)) == cfgFileNorm) return m.id;
    }
    for (const auto& m : installed) {
        if (!cfgAliasNorm.empty() && (toLowerAscii(m.alias) == cfgAliasNorm || toLowerAscii(m.id) == cfgAliasNorm)) {
            return m.id;
        }
    }
    return {};
}

std::string ModelManager::matchActiveTranslateId(const AppConfig& cfg,
                                                 const std::vector<InstalledModel>& installed) const {
    if (!cfg.ai.activeTranslateModelId.empty()) {
        for (const auto& m : installed) {
            if (m.id == cfg.ai.activeTranslateModelId) return m.id;
        }
    }
    if (cfg.ai.mode != "local_split" && !cfg.ai.managedLlama.translateAutoStart) return {};
    std::string cfgPathNorm = normalizePathForCompare(cfg.ai.managedLlama.translateModelPath);
    std::string cfgFileNorm = toLowerAscii(extractFileName(cfg.ai.managedLlama.translateModelPath));
    std::string cfgAliasNorm = toLowerAscii(cfg.ai.translateModel);
    for (const auto& m : installed) {
        if (!cfgPathNorm.empty() && normalizePathForCompare(m.modelPath) == cfgPathNorm) return m.id;
        if (!cfgFileNorm.empty() && toLowerAscii(extractFileName(m.modelPath)) == cfgFileNorm) return m.id;
    }
    for (const auto& m : installed) {
        if (!cfgAliasNorm.empty() && (toLowerAscii(m.alias) == cfgAliasNorm || toLowerAscii(m.id) == cfgAliasNorm)) {
            return m.id;
        }
    }
    return {};
}

void ModelManager::applyLocalModelSelection(AppConfig& cfg,
                                            const InstalledModel* visionModel,
                                            const InstalledModel* translateModel) {
    cfg.ai.enabled = true;
    cfg.ai.provider = "builtin_local";
    if (cfg.ai.managedLlama.serverExe.empty()) {
        cfg.ai.managedLlama.serverExe = "runtime/llama-server.exe";
    }
    if (cfg.ai.managedLlama.port <= 0) cfg.ai.managedLlama.port = 18080;
    if (cfg.ai.managedLlama.translatePort <= 0 || cfg.ai.managedLlama.translatePort == cfg.ai.managedLlama.port) {
        cfg.ai.managedLlama.translatePort = cfg.ai.managedLlama.port + 1;
    }

    if (visionModel) {
        cfg.ai.activeVisionModelId = visionModel->id;
        cfg.ai.model = visionModel->alias.empty() ? visionModel->id : visionModel->alias;
        cfg.ai.visionEnabled = visionModel->hasVision();
        cfg.ai.endpoint = "http://127.0.0.1:" + std::to_string(cfg.ai.managedLlama.port) + "/v1/chat/completions";
        cfg.ai.managedLlama.autoStart = true;
        cfg.ai.managedLlama.modelPath = visionModel->modelPath;
        cfg.ai.managedLlama.mmprojPath = visionModel->mmprojPath;
        cfg.ai.managedLlama.modelAlias = cfg.ai.model;
    } else {
        cfg.ai.activeVisionModelId.clear();
        cfg.ai.managedLlama.autoStart = false;
        cfg.ai.managedLlama.modelPath.clear();
        cfg.ai.managedLlama.mmprojPath.clear();
        cfg.ai.managedLlama.modelAlias.clear();
    }

    if (translateModel && (!visionModel || translateModel->id != visionModel->id)) {
        cfg.ai.mode = "local_split";
        cfg.ai.activeTranslateModelId = translateModel->id;
        cfg.ai.translateIsDedicatedMt = translateModel->isDedicatedMt || isDedicatedMtModelName(translateModel->displayName);
        cfg.ai.translateModel = translateModel->alias.empty() ? translateModel->id : translateModel->alias;
        cfg.ai.translateEndpoint = "http://127.0.0.1:" + std::to_string(cfg.ai.managedLlama.translatePort) + "/v1/chat/completions";
        cfg.ai.managedLlama.translateAutoStart = true;
        cfg.ai.managedLlama.translateModelPath = translateModel->modelPath;
        cfg.ai.managedLlama.translateModelAlias = cfg.ai.translateModel;
    } else {
        cfg.ai.mode = "local_vlm";
        cfg.ai.activeTranslateModelId.clear();
        cfg.ai.translateIsDedicatedMt = false;
        cfg.ai.translateModel = cfg.ai.model;
        cfg.ai.translateEndpoint = cfg.ai.endpoint;
        cfg.ai.managedLlama.translateAutoStart = false;
        cfg.ai.managedLlama.translateModelPath.clear();
        cfg.ai.managedLlama.translateModelAlias.clear();
    }
}

bool ModelManager::addManualModel(const std::string& displayName,
                                  const std::string& modelPathUtf8,
                                  const std::string& mmprojPathUtf8,
                                  ModelRole role,
                                  bool isDedicatedMt,
                                  std::string& outModelId,
                                  std::string& outError) {
    std::string mp = trimAscii(modelPathUtf8);
    std::string mm = trimAscii(mmprojPathUtf8);
    if (mp.empty()) {
        outError = "Please select a .gguf model file";
        return false;
    }
    std::wstring mpW = resolvePathW(mp);
    if (!fileExistsW(mpW)) {
        outError = "Model file does not exist";
        return false;
    }
    if (!mm.empty() && !fileExistsW(resolvePathW(mm))) {
        outError = "Vision projector (mmproj) file does not exist";
        return false;
    }

    std::string name = trimAscii(displayName);
    if (name.empty()) {
        name = stripExtension(extractFileName(mp));
    }

    std::string baseId = "manual-" + sanitizeModelSlug(name);
    auto existing = loadManualRegistry();
    std::string id = baseId;
    int suffix = 2;
    auto idTaken = [&](const std::string& cand) {
        for (const auto& e : existing) if (e.id == cand) return true;
        return false;
    };
    while (idTaken(id)) {
        id = baseId + "-" + std::to_string(suffix++);
    }

    InstalledModel m;
    m.id = id;
    m.displayName = name;
    m.alias = sanitizeModelSlug(name);
    m.role = mm.empty() ? ModelRole::TranslatorOnly : role;
    m.isDedicatedMt = isDedicatedMt || isDedicatedMtModelName(name);
    m.source = "manual";
    m.modelPath = toStoredPathUtf8(mpW);
    m.mmprojPath = mm.empty() ? "" : toStoredPathUtf8(resolvePathW(mm));
    m.isManagedLocal = false;

    existing.push_back(m);
    if (!saveManualRegistry(existing)) {
        outError = "Failed to save manual_models.json";
        return false;
    }

    outModelId = id;
    return true;
}

bool ModelManager::deleteModel(const std::string& modelId,
                               bool deleteFilesOnDisk,
                               uint64_t* outBytesFreed,
                               std::string& outError) {
    if (outBytesFreed) *outBytesFreed = 0;

    auto installed = scanInstalledModels();
    const InstalledModel* target = nullptr;
    for (const auto& m : installed) {
        if (m.id == modelId) {
            target = &m;
            break;
        }
    }
    if (!target) {
        outError = "Model not found";
        return false;
    }

    uint64_t freed = 0;
    if (target->source == "manual") {
        auto manuals = loadManualRegistry();
        manuals.erase(std::remove_if(manuals.begin(), manuals.end(),
                                     [&](const InstalledModel& m) { return m.id == modelId; }),
                      manuals.end());
        saveManualRegistry(manuals);

        if (deleteFilesOnDisk) {
            std::wstring mpW = resolvePathW(target->modelPath);
            uint64_t sz = getFileSize64W(mpW);
            if (DeleteFileW(mpW.c_str())) freed += sz;
            if (!target->mmprojPath.empty()) {
                std::wstring mmW = resolvePathW(target->mmprojPath);
                uint64_t msz = getFileSize64W(mmW);
                if (DeleteFileW(mmW.c_str())) freed += msz;
            }
        }
        if (outBytesFreed) *outBytesFreed = freed;
        return true;
    }

    // Managed or bundled local model under models/
    std::wstring mpW = resolvePathW(target->modelPath);
    if (fileExistsW(mpW)) {
        uint64_t sz = getFileSize64W(mpW);
        if (!DeleteFileW(mpW.c_str())) {
            outError = "Could not delete model file (in use or permission denied, err=" +
                       std::to_string(GetLastError()) + ")";
            return false;
        }
        freed += sz;
    }

    if (!target->mmprojPath.empty()) {
        std::wstring mmW = resolvePathW(target->mmprojPath);
        if (fileExistsW(mmW)) {
            uint64_t msz = getFileSize64W(mmW);
            if (DeleteFileW(mmW.c_str())) {
                freed += msz;
            }
        }
    }

    if (!target->folderPath.empty()) {
        std::wstring folderW = resolvePathW(target->folderPath);
        DeleteFileW((folderW + L"\\model.json").c_str());
        // Clean any leftover .part files inside this model folder
        WIN32_FIND_DATAW fd{};
        HANDLE hf = FindFirstFileW((folderW + L"\\*.part").c_str(), &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                    DeleteFileW((folderW + L"\\" + fd.cFileName).c_str());
                }
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        }
        RemoveDirectoryW(folderW.c_str());
    }

    if (outBytesFreed) *outBytesFreed = freed;
    return true;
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

    std::string url = normalizeHfBase(hfBaseUrl) +
                      "/api/models?search=" + urlEncodeComponent(q) +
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
        hit.downloads = static_cast<uint64_t>(std::max(0.0, it.get("downloads").asDouble(0.0)));
        hit.gated = it.get("gated").isBool() ? it.get("gated").asBool(false)
                                             : (it.get("gated").isString() && !it.get("gated").asString().empty());
        std::string pipe = toLowerAscii(it.get("pipeline_tag").asString());
        hit.hasVisionTag = (pipe.find("image") != std::string::npos || pipe.find("vision") != std::string::npos);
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
    std::string infoUrl = base + "/api/models/" + urlEncodePathPreserveSlashes(res.repoId);
    HttpResponse infoResp = httpGet(infoUrl, hfToken, 12000, cancelFlag);
    if (!infoResp.ok()) {
        res.error = (infoResp.statusCode == 404)
            ? ("Repository not found: " + res.repoId)
            : (infoResp.error.empty() ? ("HTTP " + std::to_string(infoResp.statusCode)) : infoResp.error);
        return res;
    }

    JsonValue infoJson;
    if (JsonValue::parse(infoResp.body, infoJson) && infoJson.isObject()) {
        res.downloads = static_cast<uint64_t>(std::max(0.0, infoJson.get("downloads").asDouble(0.0)));
        const auto& g = infoJson.get("gated");
        res.gated = g.isBool() ? g.asBool(false) : (g.isString() && !g.asString().empty() && g.asString() != "false");
    }

    std::string treeUrl = base + "/api/models/" + urlEncodePathPreserveSlashes(res.repoId) + "/tree/main";
    HttpResponse treeResp = httpGet(treeUrl, hfToken, 12000, cancelFlag);
    if (!treeResp.ok()) {
        res.error = treeResp.error.empty() ? ("HTTP " + std::to_string(treeResp.statusCode)) : treeResp.error;
        return res;
    }

    parseHfRepoTreeJson(treeResp.body, res.repoId, quantHint, res);
    if (res.gated && hfToken.empty()) {
        // Still show the files, but warn clearly if gated
        if (!res.ok) res.error = "Repository is gated (set HF Token in Advanced Config)";
    }
    return res;
}

bool ModelManager::startDownloadOfficial(const OfficialModelSpec& spec,
                                         const std::string& hfBaseUrl,
                                         const std::string& hfToken,
                                         ProgressObserver onUpdate) {
    return startDownloadInternal(spec.id, spec.displayName, spec.alias, "official",
                                 spec.hfRepo, spec.ggufFile, spec.mmprojFile,
                                 spec.approxStorageBytes, spec.role, spec.isDedicatedMt,
                                 hfBaseUrl, hfToken, std::move(onUpdate));
}

bool ModelManager::startDownloadCustom(const std::string& repoId,
                                       const std::string& displayName,
                                       const std::string& ggufFile,
                                       const std::string& mmprojFile,
                                       uint64_t expectedTotalBytes,
                                       ModelRole role,
                                       bool isDedicatedMt,
                                       const std::string& hfBaseUrl,
                                       const std::string& hfToken,
                                       ProgressObserver onUpdate) {
    std::string quant = extractQuantLabel(ggufFile);
    std::string name = trimAscii(displayName);
    if (name.empty()) name = prettifyRepoDisplayName(repoId, quant);

    std::string slugBase = repoId;
    size_t slash = slugBase.find('/');
    if (slash != std::string::npos) slugBase = slugBase.substr(slash + 1);
    std::string low = toLowerAscii(slugBase);
    if (low.size() > 5 && low.compare(low.size() - 5, 5, "-gguf") == 0) {
        slugBase.resize(slugBase.size() - 5);
    }
    std::string modelId = sanitizeModelSlug(slugBase + "-" + quant);
    std::string alias = sanitizeModelSlug(slugBase);

    return startDownloadInternal(modelId, name, alias, "market",
                                 repoId, ggufFile, mmprojFile,
                                 expectedTotalBytes, role, isDedicatedMt,
                                 hfBaseUrl, hfToken, std::move(onUpdate));
}

bool ModelManager::startDownloadInternal(const std::string& modelId,
                                         const std::string& displayName,
                                         const std::string& alias,
                                         const std::string& source,
                                         const std::string& repoId,
                                         const std::string& ggufFile,
                                         const std::string& mmprojFile,
                                         uint64_t expectedTotalBytes,
                                         ModelRole role,
                                         bool isDedicatedMt,
                                         const std::string& hfBaseUrl,
                                         const std::string& hfToken,
                                         ProgressObserver onUpdate) {
    {
        std::lock_guard<std::mutex> lock(dlMu_);
        if (dlState_.active) return false; // One download at a time to saturate bandwidth cleanly
        if (dlThread_.joinable()) {
            dlThread_.join();
        }
        if (onUpdate) observer_ = std::move(onUpdate);
        dlCancel_.store(false, std::memory_order_release);

        dlState_ = DownloadStateSnapshot{};
        dlState_.active = true;
        dlState_.modelId = modelId;
        dlState_.displayName = displayName;
        dlState_.totalBytes = expectedTotalBytes;
        dlState_.stageText = "Connecting to Hugging Face...";
    }
    notifyObserver(downloadState());

    std::string base = normalizeHfBase(hfBaseUrl);
    std::wstring folderW = modelsDir() + L"\\" + utf8ToWide(modelId);

    dlThread_ = std::thread([this, modelId, displayName, alias, source, repoId, ggufFile, mmprojFile,
                             expectedTotalBytes, role, isDedicatedMt, base, hfToken, folderW]() {
        ensureDirRecursiveW(folderW);

        struct FileTask {
            std::string remotePath;
            std::wstring localPath;
            std::string label;
        };
        std::vector<FileTask> tasks;
        tasks.push_back({ ggufFile, folderW + L"\\" + utf8ToWide(extractFileName(ggufFile)), extractFileName(ggufFile) });
        if (!mmprojFile.empty()) {
            tasks.push_back({ mmprojFile, folderW + L"\\" + utf8ToWide(extractFileName(mmprojFile)), extractFileName(mmprojFile) });
        }

        uint64_t completedPriorBytes = 0;
        bool allOk = true;
        bool wasCancelled = false;
        std::string failError;

        for (size_t i = 0; i < tasks.size(); ++i) {
            const auto& t = tasks[i];
            std::string url = base + "/" + urlEncodePathPreserveSlashes(repoId) +
                              "/resolve/main/" + urlEncodePathPreserveSlashes(t.remotePath);
            std::string stage = "Downloading " + t.label + " (" +
                                std::to_string(i + 1) + "/" + std::to_string(tasks.size()) + ")";
            {
                std::lock_guard<std::mutex> lock(dlMu_);
                dlState_.stageText = stage;
            }
            notifyObserver(downloadState());

            auto r = httpDownloadFile(
                url, t.localPath, hfToken,
                [&](uint64_t fileDl, uint64_t fileTotal, double bps) {
                    DownloadStateSnapshot snap;
                    {
                        std::lock_guard<std::mutex> lock(dlMu_);
                        dlState_.downloadedBytes = completedPriorBytes + fileDl;
                        uint64_t dynTotal = std::max(expectedTotalBytes, completedPriorBytes + fileTotal);
                        if (tasks.size() == 1 && fileTotal > 0) dynTotal = fileTotal;
                        dlState_.totalBytes = dynTotal;
                        dlState_.bytesPerSec = bps;
                        dlState_.stageText = stage;
                        snap = dlState_;
                    }
                    notifyObserver(snap);
                },
                &dlCancel_,
                true);

            if (!r.ok) {
                allOk = false;
                wasCancelled = r.cancelled;
                failError = r.error;
                break;
            }
            completedPriorBytes += r.bytesDownloaded;
        }

        if (allOk) {
            InstalledModel manifest;
            manifest.id = modelId;
            manifest.displayName = displayName;
            manifest.alias = alias.empty() ? modelId : alias;
            manifest.role = mmprojFile.empty() ? ModelRole::TranslatorOnly : role;
            manifest.isDedicatedMt = isDedicatedMt || isDedicatedMtModelName(displayName + " " + repoId);
            manifest.source = source;
            manifest.hfRepo = repoId;
            manifest.modelPath = toStoredPathUtf8(tasks[0].localPath);
            manifest.mmprojPath = (tasks.size() > 1) ? toStoredPathUtf8(tasks[1].localPath) : "";
            writeModelManifest(folderW, manifest);
            logInfo("Downloaded model '" + displayName + "' (" + formatBytesHuman(completedPriorBytes) + ")");
        } else {
            // If cancelled or failed before finishing, clean up partial folder if empty / no completed main gguf
            if (wasCancelled) {
                for (const auto& t : tasks) {
                    DeleteFileW(t.localPath.c_str());
                    DeleteFileW((t.localPath + L".part").c_str());
                }
                RemoveDirectoryW(folderW.c_str());
            }
            logWarn("Model download stopped for '" + displayName + "': " + failError);
        }

        DownloadStateSnapshot finalSnap;
        {
            std::lock_guard<std::mutex> lock(dlMu_);
            dlState_.active = false;
            dlState_.finished = true;
            dlState_.ok = allOk;
            dlState_.cancelled = wasCancelled;
            dlState_.error = failError;
            dlState_.bytesPerSec = 0.0;
            if (allOk) {
                dlState_.downloadedBytes = completedPriorBytes;
                dlState_.totalBytes = completedPriorBytes;
                dlState_.stageText = "Downloaded " + displayName;
            } else if (wasCancelled) {
                dlState_.stageText = "Download cancelled";
            } else {
                dlState_.stageText = "Download failed";
            }
            finalSnap = dlState_;
        }
        notifyObserver(finalSnap);
    });

    return true;
}

void ModelManager::setProgressObserver(ProgressObserver onUpdate) {
    std::lock_guard<std::mutex> lock(dlMu_);
    observer_ = std::move(onUpdate);
}

void ModelManager::cancelDownload() {
    dlCancel_.store(true, std::memory_order_release);
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(dlMu_);
        if (dlThread_.joinable() && dlThread_.get_id() != std::this_thread::get_id()) {
            toJoin = std::move(dlThread_);
        }
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

DownloadStateSnapshot ModelManager::downloadState() const {
    std::lock_guard<std::mutex> lock(dlMu_);
    return dlState_;
}

bool ModelManager::isDownloading() const {
    std::lock_guard<std::mutex> lock(dlMu_);
    return dlState_.active;
}

void ModelManager::notifyObserver(const DownloadStateSnapshot& snap) {
    ProgressObserver obs;
    {
        std::lock_guard<std::mutex> lock(dlMu_);
        obs = observer_;
    }
    if (obs) obs(snap);
}

} // namespace hoverdict
