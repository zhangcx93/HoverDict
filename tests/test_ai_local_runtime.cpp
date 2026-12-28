#include "test_harness.h"
#include "test_net_mocks.h"

#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "app/app_services.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::test_mock;

namespace {

void writeDummyBytes(const std::wstring& path, size_t nBytes, char fill = 'X') {
    std::ofstream f(fsPathFromWide(path), std::ios::binary | std::ios::trunc);
    const std::string payload(nBytes, fill);
    f.write(payload.data(), static_cast<std::streamsize>(payload.size()));
}

bool hasArgPair(const std::vector<std::string>& v, const std::string& k, const std::string& val) {
    for (size_t i = 0; i + 1 < v.size(); ++i) {
        if (v[i] == k && v[i + 1] == val) return true;
    }
    return false;
}

bool hasArgFlag(const std::vector<std::string>& v, const std::string& k) {
    return std::find(v.begin(), v.end(), k) != v.end();
}

} // namespace

void testModelCatalogAndManagerInvariants() {
    // 1. Official ModelCatalog role & metadata invariants
    const auto& cat = getOfficialModelCatalog();
    EXPECT_TRUE(cat.size() >= 11);
    int vlmCount = 0, mtCount = 0, speechCount = 0, ttsCount = 0;
    for (const auto& s : cat) {
        EXPECT_TRUE(!s.id.empty() && !s.displayName.empty() && s.hfRepo.find('/') != std::string::npos && !s.ggufFile.empty());
        if (s.role == ModelRole::VisionAndTranslate) {
            EXPECT_TRUE(!s.mmprojFile.empty() && s.approxStorageBytes > 500ULL * 1024ULL * 1024ULL && s.estVramGb > 0.5f);
            ++vlmCount;
        } else if (s.role == ModelRole::TranslatorOnly) {
            EXPECT_TRUE(s.approxStorageBytes > 500ULL * 1024ULL * 1024ULL && s.estVramGb > 0.5f);
            ++mtCount;
        } else if (s.role == ModelRole::SpeechRecognition) {
            EXPECT_TRUE(s.approxStorageBytes > 500ULL * 1024ULL * 1024ULL && s.estVramGb > 0.5f);
            ++speechCount;
        } else if (s.role == ModelRole::TextToSpeech) {
            EXPECT_TRUE(s.approxStorageBytes >= 20ULL * 1024ULL * 1024ULL && s.estVramGb >= 0.0f);
            ++ttsCount;
        }
    }
    EXPECT_TRUE(vlmCount >= 4 && mtCount >= 3 && speechCount >= 2 && ttsCount >= 3);
    for (const char* id : { "qwen3.5-9b-q4_k_m", "hy-mt3-7b-q4_k_m", "kokoro-82m", "lfm3-audio-2b-q4_k_m", "tiny-voca-4.5m" }) {
        EXPECT_TRUE(findOfficialModelById(id) != nullptr);
    }
    EXPECT_TRUE(isDedicatedMtModelName("Hy-MT3-7B-Q4_K_M") && !isDedicatedMtModelName("Qwen3.5-9B-Q4_K_M"));
    EXPECT_TRUE(isTtsModelName("ggml-org/Kokoro-82M-GGUF") && isTtsModelName("LiquidAI/LFM3-Audio-2B-GGUF") &&
                isTtsModelName("tiny-voca-Q8_0.gguf") && !isTtsModelName("Qwen3-ASR-1.7B-Q8_0.gguf"));
    EXPECT_TRUE(isSpeechModelName("Qwen3-ASR-1.7B-Q8_0.gguf") && !isSpeechModelName("Qwen3.5-9B-Q4_K_M.gguf"));

    // 2. parseMarketInput & parseHfRepoTreeJson
    struct MarketCase { const char* in; const char* repo; const char* quant; };
    for (const auto& c : std::vector<MarketCase>{
             { "https://huggingface.co/unsloth/Qwen3.5-9B-GGUF/tree/main", "unsloth/Qwen3.5-9B-GGUF", "" },
             { "https://hf-mirror.com/tencent/Hy-MT3-7B-GGUF:Q8_0", "tencent/Hy-MT3-7B-GGUF", "Q8_0" },
             { "Hy-MT3", "Hy-MT3", "" } }) {
        std::string r, q;
        parseMarketInput(c.in, r, q);
        EXPECT_EQ(r, std::string(c.repo));
        EXPECT_EQ(q, std::string(c.quant));
    }

    const std::string fakeTree = R"([
        {"type":"file","path":"README.md","size":1024},
        {"type":"file","path":"Qwen3.5-9B-Q8_0.gguf","size":9500000000},
        {"type":"file","path":"Qwen3.5-9B-Q4_K_M.gguf","size":5680000000},
        {"type":"file","path":"Qwen3.5-9B-Q6_K.gguf","size":7450000000},
        {"type":"file","path":"Qwen3.5-9B-BF16-00001-of-00002.gguf","size":9000000000},
        {"type":"file","path":"mtp-Qwen3.5-Q8_0.gguf","size":1000000000},
        {"type":"file","path":"mmproj-F16.gguf","size":918000000},
        {"type":"file","path":"mmproj-F32.gguf","size":1820000000}
    ])";
    MarketRepoInspect insp, inspHint;
    EXPECT_TRUE(parseHfRepoTreeJson(fakeTree, "unsloth/Qwen3.5-9B-GGUF", "", insp));
    EXPECT_EQ(insp.modelFiles.size(), static_cast<size_t>(3));
    EXPECT_EQ(insp.mmprojFiles.size(), static_cast<size_t>(2));
    EXPECT_EQ(insp.modelFiles[0].quantLabel, std::string("Q4_K_M"));
    EXPECT_EQ(insp.mmprojFiles[0].filename, std::string("mmproj-F16.gguf"));
    EXPECT_TRUE(parseHfRepoTreeJson(fakeTree, "unsloth/Qwen3.5-9B-GGUF", "Q6_K", inspHint));
    EXPECT_EQ(inspHint.modelFiles[0].quantLabel, std::string("Q6_K"));

    // 3. ModelManager scan, manual-add, TTS & ASR auto-bind exclusion, config round-trip, and delete
    const std::wstring tmpDir = tempTestDirW();
    const std::wstring testDir = tmpDir + L"hoverdict_ai_local_mm_test";
    std::error_code ec;
    std::filesystem::remove_all(fsPathFromWide(testDir), ec);
    ensureDirRecursiveW(testDir);

    writeDummyBytes(pathToWide(fsPathFromWide(testDir) / "Qwen3-VL-4B-Instruct-Q4_K_M.gguf"), 4096);
    writeDummyBytes(pathToWide(fsPathFromWide(testDir) / "mmproj-F16.gguf"), 1024);

    const std::wstring mtDir = pathToWide(fsPathFromWide(testDir) / "hy-mt3-7b-q4_k_m");
    ensureDirRecursiveW(mtDir);
    writeDummyBytes(pathToWide(fsPathFromWide(mtDir) / "Hy-MT3-7B-Q4_K_M.gguf"), 8192);
    {
        std::ofstream mf(fsPathFromWide(mtDir) / "model.json", std::ios::binary | std::ios::trunc);
        mf << R"({"id":"hy-mt3-7b-q4_k_m","display_name":"Hy-MT3 7B","alias":"hy-mt3-7b","role":"translator","is_dedicated_mt":true,"source":"official","model_file":"Hy-MT3-7B-Q4_K_M.gguf","mmproj_file":""})";
    }

    const std::wstring ttsDir = pathToWide(fsPathFromWide(testDir) / "kokoro-82m");
    ensureDirRecursiveW(ttsDir);
    writeDummyBytes(pathToWide(fsPathFromWide(ttsDir) / "Kokoro-82M-F16.gguf"), 3072);
    {
        std::ofstream mf(fsPathFromWide(ttsDir) / "model.json", std::ios::binary | std::ios::trunc);
        mf << R"({"id":"kokoro-82m","display_name":"Kokoro 82M","alias":"kokoro-82m","role":"tts","is_dedicated_mt":false,"source":"official","model_file":"Kokoro-82M-F16.gguf","mmproj_file":""})";
    }

    // TTS & ASR auto-bind exclusion: directory with ONLY TTS + ASR models must never auto-bind primary VLM
    {
        const std::wstring auxOnlyDir = tmpDir + L"hoverdict_aux_only_autobind_test";
        std::filesystem::remove_all(fsPathFromWide(auxOnlyDir), ec);
        const std::wstring tSub = pathToWide(fsPathFromWide(auxOnlyDir) / "kokoro-82m");
        const std::wstring aSub = pathToWide(fsPathFromWide(auxOnlyDir) / "qwen3-asr");
        ensureDirRecursiveW(tSub);
        ensureDirRecursiveW(aSub);
        writeDummyBytes(pathToWide(fsPathFromWide(tSub) / "Kokoro-82M-F16.gguf"), 1024);
        writeDummyBytes(pathToWide(fsPathFromWide(aSub) / "Qwen3-ASR-0.6B-Q8_0.gguf"), 1024);
        {
            std::ofstream mf1(fsPathFromWide(tSub) / "model.json", std::ios::binary | std::ios::trunc);
            mf1 << R"({"id":"kokoro-82m","display_name":"Kokoro 82M","alias":"kokoro-82m","role":"tts","model_file":"Kokoro-82M-F16.gguf"})";
            std::ofstream mf2(fsPathFromWide(aSub) / "model.json", std::ios::binary | std::ios::trunc);
            mf2 << R"({"id":"qwen3-asr","display_name":"Qwen3 ASR","alias":"qwen3-asr","role":"speech","model_file":"Qwen3-ASR-0.6B-Q8_0.gguf"})";
        }
        ModelManager auxMgr(auxOnlyDir);
        AppConfig auxCfg;
        auxCfg.ai.provider = "builtin_local";
        EXPECT_FALSE(autoBindInstalledLocalModelIfNeeded(auxCfg, auxMgr));
        EXPECT_TRUE(auxCfg.ai.activeVisionModelId.empty());
        std::filesystem::remove_all(fsPathFromWide(auxOnlyDir), ec);
    }

    const std::wstring extFile = tmpDir + L"hoverdict_ext_custom_local_rt.gguf";
    writeDummyBytes(extFile, 2048);

    ModelManager mgr(testDir);
    auto list = mgr.scanInstalledModels();
    EXPECT_EQ(list.size(), static_cast<size_t>(3));
    EXPECT_EQ(mgr.totalManagedStorageBytes(list), static_cast<uint64_t>(4096 + 1024 + 8192 + 3072));

    std::string manId, err;
    EXPECT_TRUE(mgr.addManualModel("My Custom MT", wideToUtf8(extFile), "", ModelRole::TranslatorOnly, true, manId, err));
    list = mgr.scanInstalledModels();
    EXPECT_EQ(list.size(), static_cast<size_t>(4));

    const InstalledModel *vm = nullptr, *tm = nullptr, *ttsM = nullptr;
    for (const auto& m : list) {
        if (m.id == "qwen3-vl-4b") vm = &m;
        if (m.id == "hy-mt3-7b-q4_k_m") tm = &m;
        if (m.id == "kokoro-82m") ttsM = &m;
    }
    EXPECT_TRUE(vm && vm->hasVision() && tm && tm->isDedicatedMt && ttsM && ttsM->role == ModelRole::TextToSpeech);

    AppConfig cfg;
    ModelManager::applyLocalModelSelection(cfg, vm, tm);
    cfg.ai.activeTtsModelId = "kokoro-82m";
    const std::wstring cfgPath = pathToWide(fsPathFromWide(testDir) / "test_cfg.json");
    EXPECT_TRUE(saveConfig(cfgPath, cfg));
    AppConfig loaded;
    EXPECT_TRUE(loadConfig(cfgPath, loaded));
    EXPECT_TRUE(loaded.ai.mode == "local_split" && loaded.ai.translateIsDedicatedMt && loaded.ai.managedLlama == cfg.ai.managedLlama);
    EXPECT_EQ(loaded.ai.activeVisionModelId, std::string("qwen3-vl-4b"));
    EXPECT_EQ(loaded.ai.activeTranslateModelId, std::string("hy-mt3-7b-q4_k_m"));
    EXPECT_EQ(loaded.ai.activeTtsModelId, std::string("kokoro-82m"));

    uint64_t freed = 0;
    EXPECT_TRUE(mgr.deleteModel("hy-mt3-7b-q4_k_m", true, &freed, err) && freed == 8192ULL);
    EXPECT_TRUE(mgr.deleteModel("kokoro-82m", true, &freed, err) && freed == 3072ULL);
    EXPECT_TRUE(mgr.deleteModel(manId, false, &freed, err) && fileExistsW(extFile));
    EXPECT_TRUE(mgr.deleteModel("qwen3-vl-4b", true, &freed, err) && freed == 5120ULL);
    EXPECT_EQ(mgr.scanInstalledModels().size(), static_cast<size_t>(0));
    removeFileIfExistsW(extFile);
    std::filesystem::remove_all(fsPathFromWide(testDir), ec);

    // 4. Multi-file GGUF/mmproj resume skip (condition_variable synchronized on ProgressObserver)
    {
        std::atomic<int> ggufHits{ 0 }, mmprojHits{ 0 };
        std::atomic<bool> failMmprojOnce{ true };
        const std::string fakeGguf(2048, 'G'), fakeMmproj(1536, 'M');

        TestHttpMockServer hfSrv;
        EXPECT_TRUE(hfSrv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path.find("vision.gguf") != std::string::npos) {
                ++ggufHits;
                return MockHttpReply::binary(200, "application/octet-stream", fakeGguf);
            }
            if (req.path.find("mmproj.gguf") != std::string::npos) {
                ++mmprojHits;
                if (failMmprojOnce.exchange(false)) return MockHttpReply::text(503, "temporary error");
                return MockHttpReply::binary(200, "application/octet-stream", fakeMmproj);
            }
            return MockHttpReply::text(404, "not found");
        }));

        const std::wstring dlDir = tmpDir + L"hoverdict_ai_local_resume_test";
        std::filesystem::remove_all(fsPathFromWide(dlDir), ec);
        {
            ModelManager dlMgr(dlDir);
            auto runAndWait = [&]() {
                std::mutex mu;
                std::condition_variable cv;
                bool finished = false;
                const bool started = dlMgr.startDownloadCustom(
                    "org/test-vlm-GGUF", "Test VLM", "vision.gguf", "mmproj.gguf",
                    fakeGguf.size() + fakeMmproj.size(), ModelRole::VisionAndTranslate,
                    false, hfSrv.baseUrl(), "", [&](const DownloadStateSnapshot& s) {
                        if (s.finished) {
                            std::lock_guard<std::mutex> lk(mu);
                            finished = true;
                            cv.notify_all();
                        }
                    });
                EXPECT_TRUE(started);
                std::unique_lock<std::mutex> lk(mu);
                cv.wait_for(lk, std::chrono::milliseconds(3000), [&]() { return finished || !dlMgr.isDownloading(); });
                return dlMgr.downloadState();
            };
            EXPECT_FALSE(runAndWait().ok);
            EXPECT_TRUE(ggufHits.load() == 1 && mmprojHits.load() == 1);
            EXPECT_TRUE(runAndWait().ok);
            EXPECT_TRUE(ggufHits.load() == 1 && mmprojHits.load() == 2);
        }
        std::filesystem::remove_all(fsPathFromWide(dlDir), ec);
        hfSrv.stop();
    }
}

void testHardwareAccelAndManagedLlamaContracts() {
    // 1. Table-driven parseLlamaListDevicesOutput (Vulkan, Hexagon, OpenVINO, multi-GPU discrete priority, Apple Metal0/MTL0)
    const auto mixedDevs = parseLlamaListDevicesOutput(
        "Available devices:\n"
        "  Vulkan0: NVIDIA GeForce RTX 4090 (24138 MiB, 23370 MiB free)\n"
        "  HTP0: Qualcomm Hexagon NPU (8192 MiB, 7900 MiB free)\n"
        "  OpenVINO_NPU: Intel(R) AI Boost NPU\n");
    EXPECT_EQ(mixedDevs.size(), static_cast<size_t>(3));
    EXPECT_TRUE(mixedDevs[0].id == "Vulkan0" && mixedDevs[0].isGpu && !mixedDevs[0].isNpu);
    EXPECT_TRUE(mixedDevs[1].id == "HTP0" && mixedDevs[1].isNpu && !mixedDevs[1].isGpu);
    EXPECT_TRUE(mixedDevs[2].id == "OpenVINO_NPU" && mixedDevs[2].isNpu && !mixedDevs[2].isGpu);

    const auto multiDevs = parseLlamaListDevicesOutput(
        "Available devices:\n"
        "  Vulkan0: Intel(R) UHD Graphics 770 (4096 MiB, 3800 MiB free)\n"
        "  Vulkan1: Microsoft Basic Render Driver (1024 MiB, 1024 MiB free)\n"
        "  Vulkan2: NVIDIA GeForce RTX 4070 Laptop GPU (8188 MiB, 7900 MiB free)\n");
    const HardwareAccelInventory multiInv{ true, multiDevs, {} };
    EXPECT_EQ(multiInv.primaryGpuId(), std::string("Vulkan2"));

    const auto metalDevs = parseLlamaListDevicesOutput("Available devices:\n  Metal0: Apple M3 Max (36864 MiB)\n");
    const auto mtlDevs = parseLlamaListDevicesOutput("Available devices:\n  MTL0: Apple M4 Max (49152 MiB, 42000 MiB free)\n");
    EXPECT_TRUE(metalDevs.size() == 1 && metalDevs[0].id == "Metal0" && metalDevs[0].isGpu && !metalDevs[0].isNpu);
    EXPECT_TRUE(mtlDevs.size() == 1 && mtlDevs[0].id == "MTL0" && mtlDevs[0].isGpu && !mtlDevs[0].isNpu);

    // 2. Table-driven resolveAccelLaunch, applyIdealManagedLlamaDefaults, & shouldProbeHardwareBeforeLaunch
    const HardwareAccelInventory invGpuOnly{ true, { mixedDevs[0] }, {} };
    const HardwareAccelInventory invBoth{ true, { mixedDevs[0], mixedDevs[1] }, {} };
    const HardwareAccelInventory invNone{ true, {}, {} };
    const HardwareAccelInventory invMtl{ true, mtlDevs, {} };
    const HardwareAccelInventory invUnprobed;

    struct AccelRow {
        const char* mode;
        const char* devOverride;
        int gpuLayers;
        const HardwareAccelInventory* inv;
        const char* wantBackend;
        const char* wantDevArg;
        int wantLayers;
        bool wantWarn;
    };
    const AccelRow kAccelRows[] = {
        { "auto", "",             99, &invBoth,     "GPU",                "Vulkan0",      99, false },
        { "auto", "",              0, &multiInv,    "GPU",                "Vulkan2",      99, false },
        { "auto", "",             99, &invUnprobed, "Auto",               "",             99, false },
        { "cpu",  "",             99, &invBoth,     "CPU",                "none",          0, false },
        { "npu",  "",             99, &invBoth,     "NPU",                "HTP0",         99, false },
        { "npu",  "",             99, &invGpuOnly,  "CPU (NPU fallback)", "none",          0, true  },
        { "npu",  "OpenVINO_NPU", 99, &invGpuOnly,  "NPU",                "OpenVINO_NPU", 99, false },
        { "gpu",  "",             99, &invNone,     "CPU (GPU fallback)", "none",          0, true  },
        { "gpu",  "",             99, &invMtl,      "GPU",                "MTL0",         99, false }
    };
    for (const auto& r : kAccelRows) {
        ManagedLlamaConfig ml;
        ml.accelMode = r.mode;
        ml.accelDevice = r.devOverride;
        ml.gpuLayers = r.gpuLayers;
        ml.flashAttn = "auto";
        const auto res = resolveAccelLaunch(ml, false, *r.inv);
        EXPECT_EQ(res.effectiveBackend, std::string(r.wantBackend));
        EXPECT_EQ(res.deviceArg, std::string(r.wantDevArg));
        EXPECT_EQ(res.effectiveGpuLayers, r.wantLayers);
        EXPECT_EQ(!res.warning.empty(), r.wantWarn);
        if (r.wantLayers == 0) EXPECT_TRUE(res.disableMmprojOffload && res.disableOpOffload);
    }

    ManagedLlamaConfig idealCfg;
    idealCfg.accelMode = "cpu"; idealCfg.accelDevice = "Vulkan0"; idealCfg.gpuLayers = 0;
    idealCfg.ctxSize = 1024; idealCfg.flashAttn = "off"; idealCfg.cpuThreads = 4;
    applyIdealManagedLlamaDefaults(idealCfg);
    EXPECT_TRUE(idealCfg.accelMode == "auto" && idealCfg.accelDevice.empty() && idealCfg.gpuLayers == 99 &&
                idealCfg.ctxSize == 4096 && idealCfg.flashAttn == "auto" && idealCfg.cpuThreads == 0);

    ManagedLlamaConfig probeCfg;
    probeCfg.accelMode = "auto"; EXPECT_FALSE(shouldProbeHardwareBeforeLaunch(probeCfg, false));
    probeCfg.accelMode = "gpu";  EXPECT_FALSE(shouldProbeHardwareBeforeLaunch(probeCfg, false));
    probeCfg.accelMode = "cpu";  EXPECT_FALSE(shouldProbeHardwareBeforeLaunch(probeCfg, false));
    probeCfg.accelMode = "npu";  EXPECT_TRUE(shouldProbeHardwareBeforeLaunch(probeCfg, false));
    EXPECT_FALSE(shouldProbeHardwareBeforeLaunch(probeCfg, true));
    probeCfg.accelDevice = "HTP0"; EXPECT_FALSE(shouldProbeHardwareBeforeLaunch(probeCfg, false));

    // 3. buildManagedLlamaArgs & platform environment blocks / macOS ManagedProcess
    ManagedLlamaLaunchParams lp;
    lp.modelPath = "/models/qwen.gguf";
    lp.mmprojPath = "/models/mmproj.gguf";
    lp.alias = "local-vlm";
    lp.port = 18080;
    lp.ctxSize = 4096;
    ResolvedAccelLaunch accel;
    accel.deviceArg = "Vulkan0";
    accel.effectiveGpuLayers = 99;
    accel.flashAttnArg = "auto";

    const auto winArgs = buildManagedLlamaArgs(lp, accel, false);
    EXPECT_TRUE(hasArgPair(winArgs, "--poll", "0") && hasArgPair(winArgs, "--poll-batch", "0") &&
                hasArgPair(winArgs, "--threads-http", "2") && hasArgPair(winArgs, "--cache-ram", "0") &&
                hasArgPair(winArgs, "--ctx-checkpoints", "4") && hasArgPair(winArgs, "--mmproj", "/models/mmproj.gguf") &&
                hasArgPair(winArgs, "--device", "Vulkan0") && hasArgPair(winArgs, "-ngl", "99"));
    EXPECT_FALSE(hasArgFlag(winArgs, "-t") || hasArgFlag(winArgs, "-tb") || hasArgFlag(winArgs, "--sleep-idle-seconds"));

    ManagedLlamaLaunchParams sp = lp;
    sp.ctxSize = 3072; sp.ctxCheckpoints = 0; sp.cpuThreads = 1; sp.cpuBatchThreads = 1;
    const auto spArgs = buildManagedLlamaArgs(sp, accel, false);
    EXPECT_TRUE(hasArgPair(spArgs, "-c", "3072") && hasArgPair(spArgs, "--ctx-checkpoints", "0") &&
                hasArgPair(spArgs, "-t", "1") && hasArgPair(spArgs, "-tb", "1"));

    accel.disableMmprojOffload = true;
    accel.disableOpOffload = true;
    const auto macArgs = buildManagedLlamaArgs(lp, accel, true);
    EXPECT_TRUE(hasArgPair(macArgs, "-t", "1") && hasArgPair(macArgs, "-tb", "1") &&
                hasArgFlag(macArgs, "--no-mmproj-offload") && hasArgFlag(macArgs, "--no-op-offload") &&
                !hasArgFlag(macArgs, "--sleep-idle-seconds"));

#ifdef _WIN32
    auto unpackEnv = [](const std::vector<wchar_t>& blk) {
        std::vector<std::wstring> out;
        for (size_t i = 0; i < blk.size() && blk[i] != L'\0'; ) {
            std::wstring s(&blk[i]);
            i += s.size() + 1;
            out.push_back(std::move(s));
        }
        return out;
    };
    const auto blkDef = buildManagedLlamaEnvBlock({ L"Z_VAR=1", L"PATH=C:\\Windows", L"A_VAR=ok" });
    EXPECT_TRUE(blkDef.size() >= 2 && blkDef[blkDef.size() - 1] == L'\0' && blkDef[blkDef.size() - 2] == L'\0');
    const auto itemsDef = unpackEnv(blkDef);
    EXPECT_EQ(itemsDef.size(), static_cast<size_t>(4));
    EXPECT_TRUE(itemsDef[0] == L"A_VAR=ok" && itemsDef[1] == L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM=1");
    const auto itemsOvr = unpackEnv(buildManagedLlamaEnvBlock({ L"PATH=C:\\Windows", L"ggml_vk_disable_host_visible_vidmem=0" }));
    EXPECT_EQ(itemsOvr.size(), static_cast<size_t>(2));
#endif

#ifdef __APPLE__
    const auto envDef = buildMacManagedLlamaEnvEntries({ "PATH=/usr/bin" }, { "-t", "1" }, "");
    EXPECT_TRUE(std::find(envDef.begin(), envDef.end(), "GGML_METAL_NO_RESIDENCY=1") != envDef.end());
    EXPECT_TRUE(std::find(envDef.begin(), envDef.end(), "OMP_NUM_THREADS=1") != envDef.end());
    const auto envOvr = buildMacManagedLlamaEnvEntries(
        { "PATH=/usr/bin", "GGML_METAL_NO_RESIDENCY=0", "OMP_NUM_THREADS=4" }, { "-t", "1" }, "");
    EXPECT_TRUE(std::find(envOvr.begin(), envOvr.end(), "GGML_METAL_NO_RESIDENCY=1") == envOvr.end());

    platform::ManagedProcess proc;
    platform::ProcessLaunchOptions popts;
    popts.exePathUtf8 = "/bin/sleep";
    popts.args = { "15" };
    std::string procErr;
    EXPECT_TRUE(proc.start(popts, procErr) && proc.isAlive() && proc.processId() > 0);
    proc.terminate(1000);
    EXPECT_FALSE(proc.isAlive());
#endif
}

void testLocalEndpointProbeAndIdlePredicates() {
    ai_detail::resetEndpointCapCacheForTests();

    // 1. probeEndpointModels on TestHttpMockServer: empty /api/tags, embedding filter + VLM pick, localhost/0.0.0.0, omni role split
    TestHttpMockServer srv;
    std::atomic<int> mode{ 0 }; // 0=empty, 1=standard, 2=omni+asr+tts
    EXPECT_TRUE(srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
        const int m = mode.load();
        if (req.method == "GET" && req.path == "/api/tags") {
            if (m == 0) return MockHttpReply::json(200, R"({"models":[]})");
            if (m == 2) return MockHttpReply::json(200, R"({"models":[{"name":"whisper:large-v3"},{"name":"kokoro-tts:latest"},{"name":"custom-omni:4b"}]})");
            return MockHttpReply::json(200, R"({"models":[{"name":"nomic-embed-text:latest"},{"name":"qwen3:8b"},{"name":"qwen2.5vl:3b"},{"name":"qwen3.5:4b"}]})");
        }
        if (req.method == "POST" && req.path == "/api/show") {
            return MockHttpReply::json(200, R"({"capabilities":["completion","vision","audio"]})");
        }
        return MockHttpReply::text(404, "not found");
    }));

    const auto detEmpty = LocalRuntimeManager::probeEndpointModels(srv.baseUrl() + "/v1");
    EXPECT_TRUE(detEmpty.found && detEmpty.isOllama && detEmpty.models.empty() && detEmpty.suggestedVlmModel.empty());

    mode.store(1);
    const auto detStd = LocalRuntimeManager::probeEndpointModels(srv.baseUrl());
    EXPECT_TRUE(detStd.found && detStd.isOllama && detStd.models.size() == 4);
    EXPECT_EQ(detStd.suggestedVlmModel, std::string("qwen2.5vl:3b"));

    const auto t0 = std::chrono::steady_clock::now();
    const auto detLocal = LocalRuntimeManager::probeEndpointModels("http://localhost:" + std::to_string(srv.port()) + "/v1");
    const double localMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_TRUE(detLocal.found && detLocal.isOllama && localMs < 800.0);
    EXPECT_TRUE(LocalRuntimeManager::probeEndpointModels("http://0.0.0.0:" + std::to_string(srv.port()) + "/api/chat").found);

    mode.store(2);
    const auto detRoles = LocalRuntimeManager::probeEndpointModels(srv.baseUrl());
    EXPECT_EQ(detRoles.suggestedVlmModel, std::string("custom-omni:4b"));
    EXPECT_EQ(detRoles.suggestedAsrModel, std::string("whisper:large-v3"));
    EXPECT_EQ(detRoles.suggestedTtsModel, std::string("kokoro-tts:latest"));
    probeOllamaModelCapabilities(srv.baseUrl() + "/v1/chat/completions", "custom-omni:4b");
    EXPECT_TRUE(endpointModelSupportsOllamaAudio(srv.baseUrl() + "/v1/chat/completions", "custom-omni:4b"));
    srv.stop();

    // 2. Pre-cancelled probeExternalServers, probeHardwareAccel, and ensureManagedLlamaReady (0 uncancelled host scans!)
    std::atomic<bool> preCancel{ true };
    const auto tPre = std::chrono::steady_clock::now();
    EXPECT_FALSE(LocalRuntimeManager::probeExternalServers(&preCancel).found);
    EXPECT_FALSE(LocalRuntimeManager::probeHardwareAccel("nonexistent/cancel_test/llama-server.exe", &preCancel).probed);
    HardwareAccelInventory cachedOut;
    EXPECT_FALSE(LocalRuntimeManager::tryGetCachedHardwareAccel("nonexistent/path/llama-server.exe", cachedOut));
    const double preMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tPre).count();
    EXPECT_TRUE(preMs < 100.0);

    // 3. shouldUnloadManagedLlamaForIdle 9-row table & ScopedActivityGuard
    constexpr uint64_t kTenMin = LocalRuntimeManager::kDefaultIdleUnloadMs;
    EXPECT_EQ(kTenMin, 600000ULL);
    struct IdleRow { bool running; bool standby; bool starting; int active; uint64_t lastMs; uint64_t nowMs; bool want; };
    const IdleRow kIdleRows[] = {
        { false, false, false, 0, 1000, 1000 + kTenMin,        false },
        { true,  true,  false, 0, 1000, 1000 + kTenMin,        false },
        { true,  false, true,  0, 1000, 1000 + kTenMin,        false },
        { true,  false, false, 1, 1000, 1000 + kTenMin,        false },
        { true,  false, false, 0, 0,    1000 + kTenMin,        false },
        { true,  false, false, 0, 5000, 4999,                  false },
        { true,  false, false, 0, 1000, 1000 + kTenMin - 1,    false },
        { true,  false, false, 0, 1000, 1000 + kTenMin,        true  },
        { true,  false, false, 0, 1000, 1000 + kTenMin + 5000, true  }
    };
    for (const auto& r : kIdleRows) {
        EXPECT_EQ(shouldUnloadManagedLlamaForIdle(r.running, r.standby, r.starting, r.active, r.lastMs, r.nowMs, kTenMin), r.want);
    }

    LocalRuntimeManager idleMgr;
    EXPECT_EQ(idleMgr.activeRequestCount(), 0);
    EXPECT_FALSE(idleMgr.isInStandby() || idleMgr.isRunningOrStarting());
    EXPECT_EQ(idleMgr.requestStandbyForSuspend(), static_cast<uint64_t>(0));
    EXPECT_EQ(idleMgr.requestStandbyIfIdle(platform::monotonicMs() + kTenMin, kTenMin), static_cast<uint64_t>(0));
    {
        LocalRuntimeManager::ScopedActivityGuard g1(&idleMgr);
        EXPECT_EQ(idleMgr.activeRequestCount(), 1);
        {
            LocalRuntimeManager::ScopedActivityGuard g2(&idleMgr);
            EXPECT_EQ(idleMgr.activeRequestCount(), 2);
        }
        EXPECT_EQ(idleMgr.activeRequestCount(), 1);
    }
    EXPECT_EQ(idleMgr.activeRequestCount(), 0);

    ManagedLlamaConfig dummyMl;
    dummyMl.autoStart = true; dummyMl.serverExe = "nonexistent/llama-server"; dummyMl.modelPath = "nonexistent/model.gguf";
    std::string wakeErr;
    EXPECT_FALSE(idleMgr.ensureManagedLlamaReady(dummyMl, nullptr, &preCancel, &wakeErr));
    idleMgr.requestStop();
    idleMgr.stopManagedLlama();
    ai_detail::resetEndpointCapCacheForTests();
}
