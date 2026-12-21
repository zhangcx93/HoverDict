#include "test_harness.h"

#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "ai/http_client.h"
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
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace hoverdict;

void testAsyncHttpInstantCancel() {
    std::atomic<bool> cancel{ false };
    std::thread canceller([&cancel]() {
        platform::sleepMs(40);
        cancel.store(true, std::memory_order_release);
    });
    auto t0 = std::chrono::steady_clock::now();
    HttpResponse r = httpGet("http://127.0.0.1:59997/health", "", 5000, &cancel);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    canceller.join();
    EXPECT_TRUE(!r.ok());
    EXPECT_TRUE(ms < 450.0);
    std::cout << "Async HTTP cancel latency: " << ms << " ms (" << r.error << ")\n";
}

void testModelCatalogAndManager() {
    const auto& cat = getOfficialModelCatalog();
    EXPECT_TRUE(cat.size() >= 11);
    int vlmCount = 0, mtCount = 0, speechCount = 0, ttsCount = 0;
    for (const auto& s : cat) {
        EXPECT_TRUE(!s.id.empty() && !s.displayName.empty() && s.hfRepo.find('/') != std::string::npos);
        EXPECT_TRUE(!s.ggufFile.empty());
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
    EXPECT_TRUE(findOfficialModelById("qwen3.5-9b-q4_k_m") != nullptr);
    EXPECT_TRUE(findOfficialModelById("hy-mt3-7b-q4_k_m") != nullptr);
    EXPECT_TRUE(findOfficialModelById("kokoro-82m") != nullptr);
    EXPECT_TRUE(findOfficialModelById("lfm3-audio-2b-q4_k_m") != nullptr);
    EXPECT_TRUE(findOfficialModelById("tiny-voca-4.5m") != nullptr);
    EXPECT_TRUE(isDedicatedMtModelName("Hy-MT3-7B-Q4_K_M"));
    EXPECT_TRUE(!isDedicatedMtModelName("Qwen3.5-9B-Q4_K_M"));
    EXPECT_TRUE(isTtsModelName("ggml-org/Kokoro-82M-GGUF"));
    EXPECT_TRUE(isTtsModelName("LiquidAI/LFM3-Audio-2B-GGUF"));
    EXPECT_TRUE(isTtsModelName("tiny-voca-Q8_0.gguf"));
    EXPECT_TRUE(!isTtsModelName("Qwen3.5-9B-Q4_K_M.gguf"));
    EXPECT_TRUE(!isTtsModelName("Qwen3-ASR-1.7B-Q8_0.gguf"));

    std::string repo, qh;
    parseMarketInput("https://huggingface.co/unsloth/Qwen3.5-9B-GGUF/tree/main", repo, qh);
    EXPECT_EQ(repo, std::string("unsloth/Qwen3.5-9B-GGUF"));
    EXPECT_EQ(qh, std::string(""));

    parseMarketInput("https://hf-mirror.com/tencent/Hy-MT3-7B-GGUF:Q8_0", repo, qh);
    EXPECT_EQ(repo, std::string("tencent/Hy-MT3-7B-GGUF"));
    EXPECT_EQ(qh, std::string("Q8_0"));

    parseMarketInput("Hy-MT3", repo, qh);
    EXPECT_EQ(repo, std::string("Hy-MT3"));
    EXPECT_EQ(qh, std::string(""));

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

    std::wstring tmpDir = tempTestDirW();
    std::wstring testDir = tmpDir + L"hoverdict_modelmgr_test";
    ensureDirRecursiveW(testDir);

    auto writeDummy = [](const std::wstring& p, size_t nBytes) {
        std::ofstream f(fsPathFromWide(p), std::ios::binary | std::ios::trunc);
        std::string payload(nBytes, 'X');
        f.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    };

    writeDummy(pathToWide(fsPathFromWide(testDir) / "Qwen3-VL-4B-Instruct-Q4_K_M.gguf"), 4096);
    writeDummy(pathToWide(fsPathFromWide(testDir) / "mmproj-F16.gguf"), 1024);

    std::wstring mtDir = pathToWide(fsPathFromWide(testDir) / "hy-mt3-7b-q4_k_m");
    ensureDirRecursiveW(mtDir);
    writeDummy(pathToWide(fsPathFromWide(mtDir) / "Hy-MT3-7B-Q4_K_M.gguf"), 8192);
    {
        std::ofstream mf(fsPathFromWide(mtDir) / "model.json", std::ios::binary | std::ios::trunc);
        mf << R"({"id":"hy-mt3-7b-q4_k_m","display_name":"Hy-MT3 7B","alias":"hy-mt3-7b","role":"translator","is_dedicated_mt":true,"source":"official","model_file":"Hy-MT3-7B-Q4_K_M.gguf","mmproj_file":""})";
    }

    std::wstring ttsDir = pathToWide(fsPathFromWide(testDir) / "kokoro-82m");
    ensureDirRecursiveW(ttsDir);
    writeDummy(pathToWide(fsPathFromWide(ttsDir) / "Kokoro-82M-F16.gguf"), 3072);
    {
        std::ofstream mf(fsPathFromWide(ttsDir) / "model.json", std::ios::binary | std::ios::trunc);
        mf << R"({"id":"kokoro-82m","display_name":"Kokoro 82M","alias":"kokoro-82m","role":"tts","is_dedicated_mt":false,"source":"official","model_file":"Kokoro-82M-F16.gguf","mmproj_file":""})";
    }

    std::wstring extFile = tmpDir + L"hoverdict_ext_custom.gguf";
    writeDummy(extFile, 2048);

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
    EXPECT_TRUE(vm != nullptr && vm->hasVision() && tm != nullptr && tm->isDedicatedMt);
    EXPECT_TRUE(ttsM != nullptr && ttsM->role == ModelRole::TextToSpeech && !ttsM->hasVision());

    // Auto-bind must never select a TTS model as the primary vision/translation model
    {
        std::wstring ttsOnlyDir = tmpDir + L"hoverdict_tts_only_autobind_test";
        ensureDirRecursiveW(ttsOnlyDir);
        std::wstring sub = pathToWide(fsPathFromWide(ttsOnlyDir) / "kokoro-82m");
        ensureDirRecursiveW(sub);
        writeDummy(pathToWide(fsPathFromWide(sub) / "Kokoro-82M-F16.gguf"), 1024);
        {
            std::ofstream mf(fsPathFromWide(sub) / "model.json", std::ios::binary | std::ios::trunc);
            mf << R"({"id":"kokoro-82m","display_name":"Kokoro 82M","alias":"kokoro-82m","role":"tts","is_dedicated_mt":false,"source":"official","model_file":"Kokoro-82M-F16.gguf","mmproj_file":""})";
        }
        ModelManager ttsOnlyMgr(ttsOnlyDir);
        AppConfig onlyTtsCfg;
        onlyTtsCfg.ai.provider = "builtin_local";
        onlyTtsCfg.ai.enabled = true;
        EXPECT_TRUE(!autoBindInstalledLocalModelIfNeeded(onlyTtsCfg, ttsOnlyMgr));
        EXPECT_TRUE(onlyTtsCfg.ai.activeVisionModelId.empty());
        std::error_code ec;
        std::filesystem::remove_all(fsPathFromWide(ttsOnlyDir), ec);
    }

    AppConfig cfg;
    ModelManager::applyLocalModelSelection(cfg, vm, tm);
    cfg.ai.activeTtsModelId = "kokoro-82m";
    EXPECT_EQ(cfg.ai.mode, std::string("local_split"));
    EXPECT_TRUE(cfg.ai.managedLlama.autoStart && cfg.ai.managedLlama.translateAutoStart && cfg.ai.translateIsDedicatedMt);
    EXPECT_EQ(cfg.ai.managedLlama.port, 18080);
    EXPECT_EQ(cfg.ai.managedLlama.translatePort, 18081);

    std::wstring cfgPath = pathToWide(fsPathFromWide(testDir) / "test_cfg.json");
    EXPECT_TRUE(saveConfig(cfgPath, cfg));
    AppConfig loaded;
    EXPECT_TRUE(loadConfig(cfgPath, loaded));
    EXPECT_EQ(loaded.ai.mode, std::string("local_split"));
    EXPECT_EQ(loaded.ai.activeVisionModelId, std::string("qwen3-vl-4b"));
    EXPECT_EQ(loaded.ai.activeTranslateModelId, std::string("hy-mt3-7b-q4_k_m"));
    EXPECT_EQ(loaded.ai.activeTtsModelId, std::string("kokoro-82m"));
    EXPECT_TRUE(loaded.ai.translateIsDedicatedMt && loaded.ai.managedLlama == cfg.ai.managedLlama);
    removeFileIfExistsW(cfgPath);

    uint64_t freed = 0;
    EXPECT_TRUE(mgr.deleteModel("hy-mt3-7b-q4_k_m", true, &freed, err));
    EXPECT_EQ(freed, static_cast<uint64_t>(8192));
    EXPECT_TRUE(mgr.deleteModel("kokoro-82m", true, &freed, err));
    EXPECT_EQ(freed, static_cast<uint64_t>(3072));
    EXPECT_TRUE(mgr.deleteModel(manId, false, &freed, err));
    EXPECT_TRUE(fileExistsW(extFile));
    EXPECT_TRUE(mgr.deleteModel("qwen3-vl-4b", true, &freed, err));
    EXPECT_EQ(freed, static_cast<uint64_t>(4096 + 1024));
    EXPECT_EQ(mgr.scanInstalledModels().size(), static_cast<size_t>(0));

    removeFileIfExistsW(extFile);
    removeFileIfExistsW(pathToWide(fsPathFromWide(testDir) / "manual_models.json"));
    removeEmptyDirW(testDir);
}

void testExclusiveProvidersAndHardwareAccel() {
    const std::string mixedOut =
        "Available devices:\n"
        "  Vulkan0: NVIDIA GeForce RTX 4090 (24138 MiB, 23370 MiB free)\n"
        "  HTP0: Qualcomm Hexagon NPU (8192 MiB, 7900 MiB free)\n"
        "  OpenVINO_NPU: Intel(R) AI Boost NPU\n";
    auto devs = parseLlamaListDevicesOutput(mixedOut);
    EXPECT_EQ(devs.size(), static_cast<size_t>(3));
    EXPECT_EQ(devs[0].id, std::string("Vulkan0"));
    EXPECT_TRUE(devs[0].isGpu && !devs[0].isNpu);
    EXPECT_EQ(devs[1].id, std::string("HTP0"));
    EXPECT_TRUE(devs[1].isNpu && !devs[1].isGpu);
    EXPECT_EQ(devs[2].id, std::string("OpenVINO_NPU"));
    EXPECT_TRUE(devs[2].isNpu && !devs[2].isGpu);

    HardwareAccelInventory invGpuOnly{ true, { devs[0] }, {} };
    HardwareAccelInventory invBoth{ true, { devs[0], devs[1] }, {} };
    HardwareAccelInventory invNone{ true, {}, {} };

    ManagedLlamaConfig ml;
    ml.gpuLayers = 99;
    ml.flashAttn = "auto";

    ml.accelMode = "auto";
    auto rAuto = resolveAccelLaunch(ml, false, invBoth);
    EXPECT_EQ(rAuto.effectiveBackend, std::string("GPU"));
    EXPECT_EQ(rAuto.deviceArg, std::string("Vulkan0"));
    EXPECT_EQ(rAuto.effectiveGpuLayers, 99);
    EXPECT_TRUE(!rAuto.disableMmprojOffload && !rAuto.disableOpOffload);

    ml.accelMode = "cpu";
    auto rCpu = resolveAccelLaunch(ml, false, invBoth);
    EXPECT_EQ(rCpu.effectiveBackend, std::string("CPU"));
    EXPECT_EQ(rCpu.deviceArg, std::string("none"));
    EXPECT_EQ(rCpu.effectiveGpuLayers, 0);
    EXPECT_TRUE(rCpu.disableMmprojOffload && rCpu.disableOpOffload && ml.gpuLayers == 99);

    ml.accelMode = "npu";
    auto rNpuOk = resolveAccelLaunch(ml, false, invBoth);
    EXPECT_EQ(rNpuOk.effectiveBackend, std::string("NPU"));
    EXPECT_EQ(rNpuOk.deviceArg, std::string("HTP0"));
    EXPECT_EQ(rNpuOk.effectiveGpuLayers, 99);
    EXPECT_TRUE(rNpuOk.warning.empty());

    auto rNpuFallback = resolveAccelLaunch(ml, false, invGpuOnly);
    EXPECT_EQ(rNpuFallback.deviceArg, std::string("none"));
    EXPECT_EQ(rNpuFallback.effectiveGpuLayers, 0);
    EXPECT_TRUE(rNpuFallback.disableMmprojOffload && rNpuFallback.disableOpOffload && !rNpuFallback.warning.empty());

    ml.accelDevice = "OpenVINO_NPU";
    auto rNpuOverride = resolveAccelLaunch(ml, false, invGpuOnly);
    EXPECT_EQ(rNpuOverride.deviceArg, std::string("OpenVINO_NPU"));
    EXPECT_EQ(rNpuOverride.effectiveGpuLayers, 99);
    ml.accelDevice.clear();

    ml.accelMode = "gpu";
    auto rGpuFallback = resolveAccelLaunch(ml, false, invNone);
    EXPECT_EQ(rGpuFallback.deviceArg, std::string("none"));
    EXPECT_EQ(rGpuFallback.effectiveGpuLayers, 0);
    EXPECT_TRUE(!rGpuFallback.warning.empty());

    // Multi-GPU auto selection prefers discrete high-VRAM GPU over integrated/software adapters
    {
        const std::string multiGpuOut =
            "Available devices:\n"
            "  Vulkan0: Intel(R) UHD Graphics 770 (4096 MiB, 3800 MiB free)\n"
            "  Vulkan1: Microsoft Basic Render Driver (1024 MiB, 1024 MiB free)\n"
            "  Vulkan2: NVIDIA GeForce RTX 4070 Laptop GPU (8188 MiB, 7900 MiB free)\n";
        auto mDevs = parseLlamaListDevicesOutput(multiGpuOut);
        HardwareAccelInventory multiInv{ true, mDevs, {} };
        EXPECT_EQ(multiInv.primaryGpuId(), std::string("Vulkan2"));

        ManagedLlamaConfig idealCfg;
        idealCfg.accelMode = "cpu";
        idealCfg.accelDevice = "Vulkan0";
        idealCfg.gpuLayers = 0;
        idealCfg.ctxSize = 1024;
        idealCfg.flashAttn = "off";
        idealCfg.cpuThreads = 4;
        applyIdealManagedLlamaDefaults(idealCfg);
        EXPECT_EQ(idealCfg.accelMode, std::string("auto"));
        EXPECT_EQ(idealCfg.accelDevice, std::string(""));
        EXPECT_EQ(idealCfg.gpuLayers, 99);
        EXPECT_EQ(idealCfg.ctxSize, 4096);
        EXPECT_EQ(idealCfg.flashAttn, std::string("auto"));
        EXPECT_EQ(idealCfg.cpuThreads, 0);

        // Even if gpuLayers is 0 in auto mode, resolveAccelLaunch offloads fully (99)
        ManagedLlamaConfig zeroAuto;
        zeroAuto.accelMode = "auto";
        zeroAuto.gpuLayers = 0;
        auto rBest = resolveAccelLaunch(zeroAuto, false, multiInv);
        EXPECT_EQ(rBest.effectiveBackend, std::string("GPU"));
        EXPECT_EQ(rBest.deviceArg, std::string("Vulkan2"));
        EXPECT_EQ(rBest.effectiveGpuLayers, 99);
    }

    EXPECT_EQ(inferExternalServerLabel("http://127.0.0.1:11434/v1/chat/completions"), std::string("Ollama"));
    EXPECT_EQ(inferExternalServerLabel("http://127.0.0.1:1234/v1/chat/completions"), std::string("LM Studio"));
    EXPECT_EQ(inferExternalServerLabel("http://192.168.1.50:8080/v1/chat/completions"), std::string("External Local"));

    std::wstring cfgPath = tempTestDirW() + L"hoverdict_provider_test.json";
    AppConfig cfg;
    cfg.ai.provider = "external_local";
    cfg.ai.mode = "local_split";
    cfg.ai.externalEndpoint = "http://127.0.0.1:11434/v1/chat/completions";
    cfg.ai.externalModel = "qwen2.5vl:3b";
    cfg.ai.externalTranslateModel = "qwen2.5:7b";
    cfg.ai.cloudEndpoint = "https://api.openai.com/v1/chat/completions";
    cfg.ai.cloudModel = "gpt-4o-mini";
    cfg.ai.cloudApiKey = "sk-test-123";
    cfg.ai.managedLlama.accelMode = "cpu";
    cfg.ai.managedLlama.accelDevice = "Vulkan0";
    cfg.ai.managedLlama.flashAttn = "off";
    cfg.ai.managedLlama.cpuThreads = 8;

    EXPECT_TRUE(saveConfig(cfgPath, cfg));
    AppConfig loaded;
    EXPECT_TRUE(loadConfig(cfgPath, loaded));
    EXPECT_TRUE(loaded.ai.effectiveProvider() == AiProvider::ExternalLocal && loaded.ai.effectiveIsSplit());
    EXPECT_EQ(loaded.ai.effectivePrimaryEndpoint(), std::string("http://127.0.0.1:11434/v1/chat/completions"));
    EXPECT_EQ(loaded.ai.effectivePrimaryModel(), std::string("qwen2.5vl:3b"));
    EXPECT_EQ(loaded.ai.effectiveTranslateModel(), std::string("qwen2.5:7b"));
    EXPECT_EQ(loaded.ai.effectiveTranslateEndpoint(), std::string("http://127.0.0.1:11434/v1/chat/completions"));
    EXPECT_EQ(loaded.ai.cloudApiKey, std::string("sk-test-123"));
    EXPECT_EQ(loaded.ai.managedLlama.accelMode, std::string("cpu"));
    EXPECT_EQ(loaded.ai.managedLlama.accelDevice, std::string("Vulkan0"));
    EXPECT_EQ(loaded.ai.managedLlama.flashAttn, std::string("off"));
    EXPECT_EQ(loaded.ai.managedLlama.cpuThreads, 8);

    loaded.ai.provider = "cloud_api";
    loaded.ai.mode = "openai_api";
    EXPECT_TRUE(loaded.ai.effectiveProvider() == AiProvider::CloudApi);
    EXPECT_EQ(loaded.ai.effectivePrimaryEndpoint(), std::string("https://api.openai.com/v1/chat/completions"));
    EXPECT_EQ(loaded.ai.effectivePrimaryModel(), std::string("gpt-4o-mini"));
    EXPECT_EQ(loaded.ai.effectivePrimaryApiKey(), std::string("sk-test-123"));

    {
        std::ofstream lf(fsPathFromWide(cfgPath), std::ios::binary | std::ios::trunc);
        lf << R"({"ai":{"enabled":true,"mode":"local_vlm","endpoint":"http://127.0.0.1:11434/v1/chat/completions","model":"qwen2.5vl:3b","managed_llama":{"auto_start":false}}})";
    }
    AppConfig migrated;
    EXPECT_TRUE(loadConfig(cfgPath, migrated));
    EXPECT_TRUE(migrated.ai.effectiveProvider() == AiProvider::ExternalLocal);
    EXPECT_EQ(migrated.ai.externalEndpoint, std::string("http://127.0.0.1:11434/v1/chat/completions"));
    EXPECT_EQ(migrated.ai.externalModel, std::string("qwen2.5vl:3b"));
    removeFileIfExistsW(cfgPath);
}

void testNonBlockingRuntimeHelpers() {
    ManagedLlamaConfig ml; ml.flashAttn = "auto"; ml.gpuLayers = 99;
    ml.accelMode = "auto"; EXPECT_TRUE(!shouldProbeHardwareBeforeLaunch(ml, false) && !shouldProbeHardwareBeforeLaunch(ml, true));
    ml.accelMode = "gpu";  EXPECT_TRUE(!shouldProbeHardwareBeforeLaunch(ml, false));
    ml.accelMode = "cpu";  EXPECT_TRUE(!shouldProbeHardwareBeforeLaunch(ml, false));
    ml.accelMode = "npu";  EXPECT_TRUE(shouldProbeHardwareBeforeLaunch(ml, false) && !shouldProbeHardwareBeforeLaunch(ml, true));
    ml.accelDevice = "HTP0"; EXPECT_TRUE(!shouldProbeHardwareBeforeLaunch(ml, false));
    ml.accelDevice.clear();

#ifdef _WIN32
    {
        auto unpackEnv = [](const std::vector<wchar_t>& blk) {
            std::vector<std::wstring> out;
            for (size_t i = 0; i < blk.size() && blk[i] != L'\0'; ) {
                std::wstring s(&blk[i]);
                i += s.size() + 1;
                out.push_back(std::move(s));
            }
            return out;
        };
        auto blkDef = buildManagedLlamaEnvBlock({ L"Z_VAR=1", L"PATH=C:\\Windows", L"A_VAR=ok" });
        EXPECT_TRUE(blkDef.size() >= 2 && blkDef[blkDef.size() - 1] == L'\0' && blkDef[blkDef.size() - 2] == L'\0');
        auto itemsDef = unpackEnv(blkDef);
        EXPECT_EQ(itemsDef.size(), static_cast<size_t>(4));
        EXPECT_TRUE(itemsDef[0] == L"A_VAR=ok" && itemsDef[1] == L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM=1" &&
                    itemsDef[2] == L"PATH=C:\\Windows" && itemsDef[3] == L"Z_VAR=1");

        auto itemsOvr = unpackEnv(buildManagedLlamaEnvBlock({ L"PATH=C:\\Windows", L"ggml_vk_disable_host_visible_vidmem=0" }));
        EXPECT_EQ(itemsOvr.size(), static_cast<size_t>(2));
        EXPECT_TRUE(std::find(itemsOvr.begin(), itemsOvr.end(), L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM=1") == itemsOvr.end());
        EXPECT_TRUE(std::find(itemsOvr.begin(), itemsOvr.end(), L"ggml_vk_disable_host_visible_vidmem=0") != itemsOvr.end());
    }
#endif

    // Verify Apple Metal GPU device parsing works cross-platform too
    {
        auto metalDevs = parseLlamaListDevicesOutput("Available devices:\n  Metal0: Apple M3 Max (36864 MiB)\n");
        EXPECT_EQ(metalDevs.size(), static_cast<size_t>(1));
        EXPECT_EQ(metalDevs[0].id, std::string("Metal0"));
        EXPECT_TRUE(metalDevs[0].isGpu && !metalDevs[0].isNpu);

        // Modern llama.cpp on Apple Silicon reports "MTL0: Apple M..."
        auto mtlDevs = parseLlamaListDevicesOutput(
            "Available devices:\n"
            "  MTL0: Apple M4 Max (49152 MiB, 42000 MiB free)\n");
        EXPECT_TRUE(mtlDevs.size() == 1);
        EXPECT_EQ(mtlDevs[0].id, std::string("MTL0"));
        EXPECT_TRUE(mtlDevs[0].isGpu && !mtlDevs[0].isNpu);
        HardwareAccelInventory mtlInv;
        mtlInv.probed = true;
        mtlInv.runtimeDevices = mtlDevs;
        ManagedLlamaConfig mtlCfg;
        mtlCfg.accelMode = "gpu";
        mtlCfg.gpuLayers = 99;
        auto rMtl = resolveAccelLaunch(mtlCfg, false, mtlInv);
        EXPECT_EQ(rMtl.effectiveBackend, std::string("GPU"));
        EXPECT_EQ(rMtl.deviceArg, std::string("MTL0"));
        EXPECT_EQ(rMtl.effectiveGpuLayers, 99);
    }

#ifdef __APPLE__
    // Verify macOS managed llama-server env injects GGML_METAL_NO_RESIDENCY=1 (zero 200Hz standby polling)
    // and OMP_NUM_THREADS=1 while honoring explicit user overrides.
    {
        auto envDef = buildMacManagedLlamaEnvEntries({ "PATH=/usr/bin" }, { "-t", "1" }, "");
        EXPECT_TRUE(std::find(envDef.begin(), envDef.end(), "GGML_METAL_NO_RESIDENCY=1") != envDef.end());
        EXPECT_TRUE(std::find(envDef.begin(), envDef.end(), "OMP_NUM_THREADS=1") != envDef.end());

        auto envOvr = buildMacManagedLlamaEnvEntries(
            { "PATH=/usr/bin", "GGML_METAL_NO_RESIDENCY=0", "OMP_NUM_THREADS=4" }, { "-t", "1" }, "");
        EXPECT_TRUE(std::find(envOvr.begin(), envOvr.end(), "GGML_METAL_NO_RESIDENCY=1") == envOvr.end());
        EXPECT_TRUE(std::find(envOvr.begin(), envOvr.end(), "GGML_METAL_NO_RESIDENCY=0") != envOvr.end());
        EXPECT_TRUE(std::find(envOvr.begin(), envOvr.end(), "OMP_NUM_THREADS=4") != envOvr.end());
    }

    // Verify ManagedProcess starts, reports alive, and terminates cleanly without zombies on macOS.
    {
        platform::ManagedProcess proc;
        platform::ProcessLaunchOptions popts;
        popts.exePathUtf8 = "/bin/sleep";
        popts.args = { "15" };
        popts.lowPriority = true;
        popts.killOnParentExit = true;
        std::string err;
        EXPECT_TRUE(proc.start(popts, err));
        EXPECT_TRUE(proc.isAlive() && proc.processId() > 0);
        proc.terminate(1000);
        EXPECT_TRUE(!proc.isAlive());
    }
#endif

    // Verify cross-platform managed llama-server args include --poll 0 and --threads-http 2
    // on both Windows (forceSingleCpuThread=false) and macOS (forceSingleCpuThread=true),
    // and never inject --sleep-idle-seconds (keep local LLM warm and ready with ~0% idle CPU).
    {
        auto hasPair = [](const std::vector<std::string>& v, const std::string& k, const std::string& val) {
            for (size_t i = 0; i + 1 < v.size(); ++i) {
                if (v[i] == k && v[i + 1] == val) return true;
            }
            return false;
        };
        auto hasFlag = [](const std::vector<std::string>& v, const std::string& k) {
            return std::find(v.begin(), v.end(), k) != v.end();
        };

        ManagedLlamaLaunchParams p;
        p.modelPath = "/models/qwen.gguf";
        p.mmprojPath = "/models/mmproj.gguf";
        p.alias = "local-vlm";
        p.port = 18080;
        p.ctxSize = 4096;
        p.cpuThreads = 0;

        ResolvedAccelLaunch accel;
        accel.deviceArg = "Vulkan0";
        accel.effectiveGpuLayers = 99;
        accel.flashAttnArg = "auto";

        auto winArgs = buildManagedLlamaArgs(p, accel, /*forceSingleCpuThread=*/false);
        EXPECT_TRUE(hasPair(winArgs, "--poll", "0"));
        EXPECT_TRUE(hasPair(winArgs, "--poll-batch", "0"));
        EXPECT_TRUE(hasPair(winArgs, "--threads-http", "2"));
        EXPECT_TRUE(hasPair(winArgs, "--cache-ram", "0"));
        EXPECT_TRUE(hasPair(winArgs, "--ctx-checkpoints", "4"));
        EXPECT_TRUE(hasPair(winArgs, "--mmproj", "/models/mmproj.gguf"));
        EXPECT_TRUE(hasPair(winArgs, "--device", "Vulkan0"));
        EXPECT_TRUE(hasPair(winArgs, "-ngl", "99"));
        EXPECT_TRUE(!hasFlag(winArgs, "-t"));
        EXPECT_TRUE(!hasFlag(winArgs, "-tb"));
        EXPECT_TRUE(!hasFlag(winArgs, "--sleep-idle-seconds"));

        ManagedLlamaLaunchParams speechP = p;
        speechP.ctxSize = 3072;
        speechP.cacheRamMiB = 0;
        speechP.ctxCheckpoints = 0;
        speechP.cpuThreads = 1;
        speechP.cpuBatchThreads = 1;
        auto speechArgs = buildManagedLlamaArgs(speechP, accel, /*forceSingleCpuThread=*/false);
        EXPECT_TRUE(hasPair(speechArgs, "-c", "3072"));
        EXPECT_TRUE(hasPair(speechArgs, "--cache-ram", "0"));
        EXPECT_TRUE(hasPair(speechArgs, "--ctx-checkpoints", "0"));
        EXPECT_TRUE(hasPair(speechArgs, "-t", "1"));
        EXPECT_TRUE(hasPair(speechArgs, "-tb", "1"));
        EXPECT_TRUE(hasPair(speechArgs, "--poll-batch", "0"));

        p.cpuThreads = 6;
        auto winThreaded = buildManagedLlamaArgs(p, accel, /*forceSingleCpuThread=*/false);
        EXPECT_TRUE(hasPair(winThreaded, "-t", "6"));
        EXPECT_TRUE(!hasFlag(winThreaded, "-tb"));

        p.cpuThreads = 0;
        accel.disableMmprojOffload = true;
        accel.disableOpOffload = true;
        auto macArgs = buildManagedLlamaArgs(p, accel, /*forceSingleCpuThread=*/true);
        EXPECT_TRUE(hasPair(macArgs, "-t", "1"));
        EXPECT_TRUE(hasPair(macArgs, "-tb", "1"));
        EXPECT_TRUE(hasPair(macArgs, "--poll", "0"));
        EXPECT_TRUE(hasPair(macArgs, "--threads-http", "2"));
        EXPECT_TRUE(hasFlag(macArgs, "--no-mmproj-offload"));
        EXPECT_TRUE(hasFlag(macArgs, "--no-op-offload"));
        EXPECT_TRUE(!hasFlag(macArgs, "--sleep-idle-seconds"));
    }

    // Verify shared AppServices helpers: ActiveModelsGuard, HistoryUiSyncGate, formatLocalizedAiStatus
    {
        AppConfig cfg;
        cfg.ai.managedLlama.modelPath = "models/Qwen3-VL.gguf";
        cfg.ai.managedLlama.translateModelPath = "models/Hunyuan-MT.gguf";
        cfg.ai.activeVisionModelId = "qwen3-vl-4b";
        cfg.ai.activeTranslateModelId = "hunyuan-mt-7b";

        ActiveModelsGuard guard;
        guard.update(cfg);
        InstalledModel m1; m1.modelPath = "MODELS/qwen3-vl.gguf";
        InstalledModel m2; m2.id = "hunyuan-mt-7b";
        InstalledModel m3; m3.id = "other-model"; m3.modelPath = "models/other.gguf";
        InstalledModel mEmpty;
        EXPECT_TRUE(guard.matches(m1));
        EXPECT_TRUE(guard.matches(m2));
        EXPECT_TRUE(!guard.matches(m3));
        EXPECT_TRUE(!guard.matches(mEmpty));

        HistoryUiSyncGate gate;
        EXPECT_TRUE(gate.requestUpdate(10, true, false, false, false));
        gate.setPopupVisible(true);
        EXPECT_TRUE(!gate.requestUpdate(11, true, true, true, false));
        EXPECT_TRUE(!gate.requestUpdate(12, false, true, true, false)); // preserves scrollToStart=true
        uint64_t flushId = 0;
        bool flushScroll = false;
        EXPECT_TRUE(!gate.takePendingIfReady(true, true, false, flushId, flushScroll));
        gate.setPopupVisible(false);
        // Still deferred if word highlight is visible over an empty-rail Main Window
        EXPECT_TRUE(!gate.takePendingIfReady(true, false, true, flushId, flushScroll));
        EXPECT_TRUE(gate.takePendingIfReady(true, false, false, flushId, flushScroll));
        EXPECT_EQ(flushId, static_cast<uint64_t>(12));
        EXPECT_TRUE(flushScroll);
        EXPECT_TRUE(!gate.takePendingIfReady(true, false, false, flushId, flushScroll));

        AppConfig aiCfg;
        aiCfg.uiLanguage = "en";
        aiCfg.ai.enabled = false;
        aiCfg.ai.provider = "off";
        auto stOff = formatLocalizedAiStatus(aiCfg);
        EXPECT_TRUE(!stOff.ready && !stOff.text.empty());

        aiCfg.ai.enabled = true;
        aiCfg.ai.provider = "cloud_api";
        aiCfg.ai.cloudEndpoint = "https://api.openai.com/v1/chat/completions";
        aiCfg.ai.cloudModel = "gpt-4o-mini";
        aiCfg.ai.cloudApiKey = "sk-test";
        auto stCloud = formatLocalizedAiStatus(aiCfg);
        EXPECT_TRUE(stCloud.ready && stCloud.text.find("gpt-4o-mini") != std::string::npos);

        aiCfg.ai.cloudModel.clear();
        auto stUnconf = formatLocalizedAiStatus(aiCfg);
        EXPECT_TRUE(!stUnconf.ready && !stUnconf.text.empty());

        // AppServices historyEnabled lifecycle: disabled skips recording & disk writes, re-enabling restores disk data
        {
            std::string histPath = wideToUtf8(tempTestDirW() + L"hoverdict_test_history_toggle.json");
            removeFileIfExistsUtf8(histPath);

            AppServices svc;
            svc.setHistoryEnabled(false);
            svc.initHistoryPath(histPath, false);
            EXPECT_TRUE(!svc.isHistoryEnabled());
            EXPECT_EQ(svc.recordManualSearch(1, "ephemeral", false, nullptr, "English"), static_cast<uint64_t>(0));
            EXPECT_TRUE(svc.history().empty());
            svc.shutdownCore(true);
            EXPECT_TRUE(!fileExistsUtf8(histPath));

            // Enable, record one entry, persist to disk
            AppServices svc2;
            svc2.setHistoryEnabled(true);
            svc2.initHistoryPath(histPath, true);
            uint64_t id = svc2.recordManualSearch(2, "resilient", false, nullptr, "English");
            EXPECT_TRUE(id != 0);
            EXPECT_EQ(svc2.history().size(), static_cast<size_t>(1));
            svc2.shutdownCore(true);
            EXPECT_TRUE(fileExistsUtf8(histPath));

            // Disabling clears in-memory history without wiping disk; re-enabling reloads from disk
            AppServices svc3;
            svc3.setHistoryEnabled(true);
            svc3.initHistoryPath(histPath, true);
            EXPECT_EQ(svc3.history().size(), static_cast<size_t>(1));
            svc3.setHistoryEnabled(false);
            EXPECT_TRUE(svc3.history().empty());
            EXPECT_EQ(svc3.recordManualSearch(3, "ignored", false, nullptr, "English"), static_cast<uint64_t>(0));
            svc3.setHistoryEnabled(true);
            EXPECT_EQ(svc3.history().size(), static_cast<size_t>(1));
            EXPECT_EQ(svc3.history().items()[0].query, std::string("resilient"));
            svc3.shutdownCore(false);
            removeFileIfExistsUtf8(histPath);
        }
    }

    ml.accelMode = "auto";
    HardwareAccelInventory unprobed;
    auto rAuto = resolveAccelLaunch(ml, false, unprobed);
    EXPECT_EQ(rAuto.effectiveBackend, std::string("Auto"));
    EXPECT_EQ(rAuto.deviceArg, std::string(""));
    EXPECT_EQ(rAuto.effectiveGpuLayers, 99);
    EXPECT_EQ(rAuto.flashAttnArg, std::string("auto"));

    auto elapsedMs = [](std::chrono::steady_clock::time_point start) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    };

    auto t0 = std::chrono::steady_clock::now();
    HardwareAccelInventory cachedOut;
    EXPECT_TRUE(!LocalRuntimeManager::tryGetCachedHardwareAccel("nonexistent/path/llama-server.exe", cachedOut));
    EXPECT_TRUE(elapsedMs(t0) < 50.0);

    auto t1 = std::chrono::steady_clock::now();
    EXPECT_TRUE(!LocalRuntimeManager::isLocalPortListening(59127));
    EXPECT_TRUE(elapsedMs(t1) < 50.0);

    {
        std::atomic<bool> cancelWait{ false };
        std::thread canceler([&]() { platform::sleepMs(35); cancelWait.store(true, std::memory_order_release); });
        auto tw0 = std::chrono::steady_clock::now();
        bool ok = LocalRuntimeManager::waitUntilHealthy(59127, 10000, &cancelWait);
        double waitMs = elapsedMs(tw0);
        canceler.join();
        EXPECT_TRUE(!ok && waitMs < 250.0);
    }

    {
        std::atomic<bool> preCancel{ true };
        auto tp0 = std::chrono::steady_clock::now();
        auto p1 = LocalRuntimeManager::probeHardwareAccel("nonexistent/cancel_test/llama-server.exe", &preCancel);
        EXPECT_TRUE(!p1.probed && elapsedMs(tp0) < 50.0);

        std::atomic<bool> noCancel{ false };
        HardwareAccelInventory r1, r2;
        std::thread th1([&]() { r1 = LocalRuntimeManager::probeHardwareAccel("nonexistent/dedup_test/llama-server.exe", &noCancel); });
        std::thread th2([&]() { r2 = LocalRuntimeManager::probeHardwareAccel("nonexistent/dedup_test/llama-server.exe", &noCancel); });
        th1.join(); th2.join();
        EXPECT_TRUE(r1.probed && r2.probed);
    }

    std::atomic<bool> cancel{ false };
    auto t2 = std::chrono::steady_clock::now();
    (void)LocalRuntimeManager::probeExternalServers(&cancel);
    EXPECT_TRUE(elapsedMs(t2) < 1500.0);

    LocalRuntimeManager mgr;
    auto t3 = std::chrono::steady_clock::now();
    mgr.requestStop();
    mgr.stopManagedLlama();
    EXPECT_TRUE(elapsedMs(t3) < 50.0);

    // Managed llama-server idle auto-unload & standby lifecycle invariants
    {
        constexpr uint64_t kTenMin = LocalRuntimeManager::kDefaultIdleUnloadMs;
        EXPECT_EQ(kTenMin, 600000ULL);
        EXPECT_TRUE(!shouldUnloadManagedLlamaForIdle(false, false, false, 0, 1000, 1000 + kTenMin, kTenMin));
        EXPECT_TRUE(!shouldUnloadManagedLlamaForIdle(true, true, false, 0, 1000, 1000 + kTenMin, kTenMin));
        EXPECT_TRUE(!shouldUnloadManagedLlamaForIdle(true, false, true, 0, 1000, 1000 + kTenMin, kTenMin));
        EXPECT_TRUE(!shouldUnloadManagedLlamaForIdle(true, false, false, 1, 1000, 1000 + kTenMin, kTenMin));
        EXPECT_TRUE(!shouldUnloadManagedLlamaForIdle(true, false, false, 0, 0, 1000 + kTenMin, kTenMin));
        EXPECT_TRUE(!shouldUnloadManagedLlamaForIdle(true, false, false, 0, 5000, 4999, kTenMin));
        EXPECT_TRUE(!shouldUnloadManagedLlamaForIdle(true, false, false, 0, 1000, 1000 + kTenMin - 1, kTenMin));
        EXPECT_TRUE(shouldUnloadManagedLlamaForIdle(true, false, false, 0, 1000, 1000 + kTenMin, kTenMin));
        EXPECT_TRUE(shouldUnloadManagedLlamaForIdle(true, false, false, 0, 1000, 1000 + kTenMin + 5000, kTenMin));

        LocalRuntimeManager idleMgr;
        EXPECT_EQ(idleMgr.activeRequestCount(), 0);
        EXPECT_TRUE(!idleMgr.isInStandby());
        EXPECT_TRUE(!idleMgr.isRunningOrStarting());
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

        // Pre-cancelled ensureManagedLlamaReady must abort immediately without spawning
        ManagedLlamaConfig dummyMl;
        dummyMl.autoStart = true;
        dummyMl.serverExe = "nonexistent/llama-server";
        dummyMl.modelPath = "nonexistent/model.gguf";
        std::atomic<bool> preCancelWake{ true };
        auto twWake = std::chrono::steady_clock::now();
        std::string wakeErr;
        EXPECT_TRUE(!idleMgr.ensureManagedLlamaReady(dummyMl, nullptr, &preCancelWake, &wakeErr));
        EXPECT_TRUE(elapsedMs(twWake) < 50.0);

        // Standby status label formats cleanly across locales
        AppConfig stCfg;
        stCfg.uiLanguage = "en";
        stCfg.ai.enabled = true;
        stCfg.ai.provider = "builtin_local";
        stCfg.ai.managedLlama.modelAlias = "qwen3.5-4b";
        EXPECT_TRUE(formatStandbyAiStatus(stCfg).find("qwen3.5-4b") != std::string::npos);
        EXPECT_TRUE(formatStandbyAiStatus(stCfg).find("Standby") != std::string::npos);
        stCfg.uiLanguage = "zh-Hans";
        EXPECT_TRUE(formatStandbyAiStatus(stCfg).find("\xE5\xBE\x85\xE6\x9C\xBA\xE4\xB8\xAD") != std::string::npos);

        // AppServices::prepareLocalAiForRequest respects cancellation & non-builtin providers immediately
        AppServices svc;
        AppConfig cloudCfg;
        cloudCfg.ai.enabled = true;
        cloudCfg.ai.provider = "cloud_api";
        std::shared_ptr<void> guard;
        std::string prepErr;
        std::atomic<bool> noCancel{ false };
        EXPECT_TRUE(svc.prepareLocalAiForRequest(cloudCfg, &noCancel, guard, prepErr));
        EXPECT_TRUE(guard == nullptr);
        EXPECT_TRUE(!svc.prepareLocalAiForRequest(stCfg, &preCancelWake, guard, prepErr));
    }
}

void testCloudApiOptimizations() {
    using namespace hoverdict::ai_detail;

    // 1. Default reasoning_effort selection per provider/model
    const std::string gemEp = "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions";
    EXPECT_EQ(chooseDefaultReasoningEffort(gemEp, "gemini-3.5-flash-lite"), std::string("minimal"));
    EXPECT_EQ(chooseDefaultReasoningEffort(gemEp, "gemini-3.6-flash"), std::string("minimal"));
    EXPECT_EQ(chooseDefaultReasoningEffort(gemEp, "gemini-helium"), std::string("minimal"));
    EXPECT_EQ(chooseDefaultReasoningEffort(gemEp, "gemini-4-helium"), std::string("minimal"));
    EXPECT_EQ(chooseDefaultReasoningEffort(gemEp, "gemini-4-hydrogen"), std::string("low"));
    EXPECT_EQ(chooseDefaultReasoningEffort(gemEp, "gemini-2.5-flash"), std::string("none"));
    EXPECT_EQ(chooseDefaultReasoningEffort(gemEp, "gemini-2.5-pro"), std::string("low"));
    EXPECT_EQ(chooseDefaultReasoningEffort("https://openrouter.ai/api/v1/chat/completions", "google/gemini-3.5-flash-lite"),
              std::string("minimal"));
    EXPECT_EQ(chooseDefaultReasoningEffort("https://api.openai.com/v1/chat/completions", "gpt-5-mini"), std::string("minimal"));
    EXPECT_EQ(chooseDefaultReasoningEffort("https://api.openai.com/v1/chat/completions", "o3-mini"), std::string("low"));
    EXPECT_EQ(chooseDefaultReasoningEffort("https://api.openai.com/v1/chat/completions", "gpt-4o-mini"), std::string(""));
    EXPECT_EQ(chooseDefaultReasoningEffort("https://api.deepseek.com/v1/chat/completions", "deepseek-chat"), std::string(""));
    EXPECT_EQ(chooseDefaultReasoningEffort("http://127.0.0.1:18080/v1/chat/completions", "gemini-3.5-flash-lite"), std::string(""));

    // 2. API error message extraction (Gemini array wrapper + OpenAI object + empty fallbacks)
    const std::string gem402 = R"([{"error":{"code":402,"message":"Your prepayment credits are depleted. Please go to AI Studio at https://ai.studio/projects to manage your project and billing.","status":"FAILED_PRECONDITION"}}])";
    std::string parsed402 = extractApiErrorMessage(402, gem402);
    EXPECT_EQ(parsed402, std::string("HTTP 402: Your prepayment credits are depleted."));

    const std::string oai401 = R"({"error":{"message":"Incorrect API key provided."}})";
    EXPECT_EQ(extractApiErrorMessage(401, oai401), std::string("HTTP 401: Incorrect API key provided."));
    EXPECT_TRUE(extractApiErrorMessage(503, "").find("503") != std::string::npos);
    EXPECT_TRUE(extractApiErrorMessage(429, "").find("429") != std::string::npos);

    // 3. Smart Cloud Vision gating heuristic
    ScreenContext ideCtx{ "window", "HoverDict - CMakeLists.txt", "Antigravity IDE.exe", {} };
    OcrHit cleanProse;
    cleanProse.found = true;
    cleanProse.word = "prompt";
    cleanProse.rawToken = "prompt";
    cleanProse.hasSentenceContext = true;
    cleanProse.sentence = "Check what happens when I hover over the word prompt in this sentence.";
    EXPECT_TRUE(!shouldAttachVisionForCloudLookup(cleanProse, /*offlineDictFound=*/true, ideCtx));

    // Must attach vision when dict misses (e.g. OCR typo "optimizations-will" or rare/foreign term)
    EXPECT_TRUE(shouldAttachVisionForCloudLookup(cleanProse, /*offlineDictFound=*/false, ideCtx));

    // Must attach vision for standalone UI button / menu item (no sentence context)
    OcrHit uiBtn = cleanProse;
    uiBtn.hasSentenceContext = false;
    uiBtn.sentence = "Play";
    uiBtn.word = "Play";
    EXPECT_TRUE(shouldAttachVisionForCloudLookup(uiBtn, true, ideCtx));

    // Must attach vision for provisional CJK char, OCR miss, fullscreen game, desktop, taskbar
    OcrHit cjkChar = cleanProse;
    cjkChar.isProvisionalCjkChar = true;
    EXPECT_TRUE(shouldAttachVisionForCloudLookup(cjkChar, true, ideCtx));

    OcrHit miss;
    miss.found = false;
    EXPECT_TRUE(shouldAttachVisionForCloudLookup(miss, false, ideCtx));

    ScreenContext gameCtx{ "fullscreen", "Elden Ring", "eldenring.exe", {} };
    ScreenContext deskCtx{ "desktop", "Windows Desktop", "explorer.exe", {} };
    EXPECT_TRUE(shouldAttachVisionForCloudLookup(cleanProse, true, gameCtx));
    EXPECT_TRUE(shouldAttachVisionForCloudLookup(cleanProse, true, deskCtx));

    // 4. Specialized connector detection, URL resolution, payloads, and parsers
    EXPECT_TRUE(detectCloudConnector("https://generativelanguage.googleapis.com/v1beta") == CloudConnectorKind::GeminiNative);
    EXPECT_TRUE(detectCloudConnector("https://generativelanguage.googleapis.com/v1beta/openai/chat/completions") == CloudConnectorKind::GeminiNative);
    EXPECT_TRUE(detectCloudConnector("https://api.openai.com/v1/chat/completions") == CloudConnectorKind::OpenAiNative);
    EXPECT_TRUE(detectCloudConnector("https://api.deepseek.com/v1/chat/completions") == CloudConnectorKind::DeepSeek);
    EXPECT_TRUE(detectCloudConnector("https://openrouter.ai/api/v1/chat/completions") == CloudConnectorKind::GenericOpenAi);
    EXPECT_TRUE(detectCloudConnector("http://127.0.0.1:18080/v1/chat/completions") == CloudConnectorKind::GenericOpenAi);

    EXPECT_TRUE(endpointSupportsVision("https://generativelanguage.googleapis.com/v1beta"));
    EXPECT_TRUE(endpointSupportsVision("https://api.openai.com/v1/chat/completions"));
    EXPECT_TRUE(!endpointSupportsVision("https://api.deepseek.com/v1/chat/completions"));
    EXPECT_TRUE(endpointSupportsVision("https://openrouter.ai/api/v1/chat/completions"));

    EXPECT_EQ(buildGeminiNativeUrl("https://generativelanguage.googleapis.com/v1beta", "gemini-3.5-flash-lite"),
              std::string("https://generativelanguage.googleapis.com/v1beta/models/gemini-3.5-flash-lite:generateContent"));
    EXPECT_EQ(buildGeminiNativeUrl("https://generativelanguage.googleapis.com/v1beta/openai/chat/completions", "models/gemini-3.6-flash"),
              std::string("https://generativelanguage.googleapis.com/v1beta/models/gemini-3.6-flash:generateContent"));
    EXPECT_EQ(buildGeminiNativeUrl("https://generativelanguage.googleapis.com/v1beta/models/gemini-3.5-flash-lite:generateContent", "gemini-3.5-flash-lite"),
              std::string("https://generativelanguage.googleapis.com/v1beta/models/gemini-3.5-flash-lite:generateContent"));

    // 4a. Gemini Native payload (text + vision LOW/MEDIUM + 2.5 thinkingBudget)
    std::vector<uint8_t> dummyJpeg{ 0xFF, 0xD8, 0xFF, 0xD9 };
    {
        ChatCallRequest req;
        req.endpoint = "https://generativelanguage.googleapis.com/v1beta";
        req.model = "gemini-3.5-flash-lite";
        req.systemPrompt = "sys";
        req.userText = "usr";
        req.schema = AiJsonSchemaKind::HoverExplain;
        req.maxTokens = 512;

        JsonValue pText = buildGeminiNativePayload(req);
        EXPECT_TRUE(pText.has("systemInstruction") && pText.has("contents") && pText.has("generationConfig"));
        const auto& gc = pText.get("generationConfig");
        EXPECT_EQ(gc.get("responseMimeType").asString(), std::string("application/json"));
        EXPECT_EQ(gc.get("responseSchema").get("type").asString(), std::string("OBJECT"));
        EXPECT_EQ(gc.get("responseSchema").get("propertyOrdering").asArray().size(), static_cast<size_t>(12));
        EXPECT_TRUE(gc.get("responseSchema").get("properties").has("lang") &&
                    gc.get("responseSchema").get("properties").has("typo_of") &&
                    gc.get("responseSchema").get("properties").has("phonetic") &&
                    gc.get("responseSchema").get("properties").has("lemma") &&
                    gc.get("responseSchema").get("properties").has("dict_def") &&
                    gc.get("responseSchema").get("properties").has("alignments"));
        const auto& gemAlign = gc.get("responseSchema").get("properties").get("alignments");
        EXPECT_EQ(gemAlign.get("type").asString(), std::string("ARRAY"));
        EXPECT_EQ(gemAlign.get("maxItems").asInt(0), 64);
        EXPECT_EQ(gemAlign.get("items").get("type").asString(), std::string("OBJECT"));
        EXPECT_TRUE(gemAlign.get("items").get("properties").has("s") &&
                    gemAlign.get("items").get("properties").has("t"));
        EXPECT_EQ(gc.get("thinkingConfig").get("thinkingLevel").asString(), std::string("MINIMAL"));
        EXPECT_TRUE(!gc.has("mediaResolution"));

        req.jpegImage = &dummyJpeg;
        req.imageDetail = "low";
        JsonValue pVisLow = buildGeminiNativePayload(req);
        EXPECT_EQ(pVisLow.get("generationConfig").get("mediaResolution").asString(), std::string("MEDIA_RESOLUTION_LOW"));
        const auto& parts = pVisLow.get("contents").asArray()[0].get("parts").asArray();
        EXPECT_EQ(parts.size(), static_cast<size_t>(2));
        EXPECT_EQ(parts[1].get("inlineData").get("mimeType").asString(), std::string("image/jpeg"));

        req.imageDetail = nullptr;
        JsonValue pVisMed = buildGeminiNativePayload(req);
        EXPECT_EQ(pVisMed.get("generationConfig").get("mediaResolution").asString(), std::string("MEDIA_RESOLUTION_MEDIUM"));

        req.model = "gemini-2.5-flash";
        JsonValue p25 = buildGeminiNativePayload(req);
        EXPECT_EQ(p25.get("generationConfig").get("thinkingConfig").get("thinkingBudget").asInt(-1), 0);

        req.model = "gemini-2.5-pro";
        JsonValue p25Pro = buildGeminiNativePayload(req);
        EXPECT_EQ(p25Pro.get("generationConfig").get("thinkingConfig").get("thinkingBudget").asInt(-1), 128);
    }

    // 4b. Gemini Native response parser (skips thought parts + parses usageMetadata)
    {
        const std::string gemResp = R"({
            "candidates":[{"content":{"parts":[
                {"thought":true,"text":"internal reasoning"},
                {"text":"{\"word\":\"prompt\",\"context_meaning\":\"提示\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}"}
            ]},"finishReason":"STOP"}],
            "usageMetadata":{"promptTokenCount":302,"candidatesTokenCount":61,"cachedContentTokenCount":120,
                "promptTokensDetails":[{"modality":"TEXT","tokenCount":29},{"modality":"IMAGE","tokenCount":273}]}
        })";
        std::string txt, usage, err;
        EXPECT_TRUE(parseGeminiNativeResponse(gemResp, txt, usage, err));
        EXPECT_TRUE(txt.find("internal reasoning") == std::string::npos);
        EXPECT_TRUE(txt.find("\"word\":\"prompt\"") != std::string::npos);
        EXPECT_EQ(usage, std::string("in=302(img=273) out=61 cached=120"));

        const std::string gemBlocked = R"({"promptFeedback":{"blockReason":"SAFETY"}})";
        EXPECT_TRUE(!parseGeminiNativeResponse(gemBlocked, txt, usage, err));
        EXPECT_TRUE(err.find("SAFETY") != std::string::npos);

        // Gemini MAX_TOKENS truncation + thoughtsTokenCount reporting
        const std::string gemTrunc = R"({
            "candidates":[{"content":{"parts":[{"text":"{\"word\":\"glyph\""}]},"finishReason":"MAX_TOKENS"}],
            "usageMetadata":{"promptTokenCount":500,"candidatesTokenCount":100,"thoughtsTokenCount":900}
        })";
        bool thinkUsed = false, truncated = false;
        std::string finishReason;
        EXPECT_TRUE(parseGeminiNativeResponse(gemTrunc, txt, usage, err, &thinkUsed, &truncated, &finishReason));
        EXPECT_TRUE(truncated && !thinkUsed);
        EXPECT_EQ(finishReason, std::string("MAX_TOKENS"));
        EXPECT_TRUE(usage.find("think=900") != std::string::npos);

        // Gemini empty text with thoughtsTokenCount sets thinkingConsumed=true for retry
        const std::string gemEmptyThink = R"({
            "candidates":[{"content":{"parts":[{"thought":true,"text":"reasoning..."}]},"finishReason":"MAX_TOKENS"}],
            "usageMetadata":{"promptTokenCount":500,"candidatesTokenCount":0,"thoughtsTokenCount":1100}
        })";
        EXPECT_TRUE(!parseGeminiNativeResponse(gemEmptyThink, txt, usage, err, &thinkUsed, &truncated, &finishReason));
        EXPECT_TRUE(thinkUsed && truncated);
    }

    // 4c. OpenAI Native payload (Structured Outputs strict json_schema + GPT-5 reasoning rules)
    {
        ChatCallRequest req;
        req.endpoint = "https://api.openai.com/v1/chat/completions";
        req.model = "gpt-4o-mini";
        req.systemPrompt = "sys";
        req.userText = "usr";
        req.jpegImage = &dummyJpeg;
        req.imageDetail = "low";
        req.schema = AiJsonSchemaKind::HoverExplain;
        req.maxTokens = 512;

        JsonValue p4o = buildOpenAiCompatiblePayload(req, CloudConnectorKind::OpenAiNative);
        EXPECT_EQ(p4o.get("max_tokens").asInt(), 512);
        EXPECT_TRUE(!p4o.has("max_completion_tokens") && !p4o.has("reasoning_effort"));
        EXPECT_EQ(p4o.get("response_format").get("type").asString(), std::string("json_schema"));
        EXPECT_TRUE(p4o.get("response_format").get("json_schema").get("strict").asBool());
        EXPECT_TRUE(!p4o.get("response_format").get("json_schema").get("schema").get("additionalProperties").asBool(true));
        const auto& oaiAlign = p4o.get("response_format").get("json_schema").get("schema").get("properties").get("alignments");
        EXPECT_EQ(oaiAlign.get("type").asString(), std::string("array"));
        EXPECT_TRUE(!oaiAlign.has("maxItems")); // OpenAI strict json_schema rejects maxItems
        EXPECT_EQ(oaiAlign.get("items").get("type").asString(), std::string("object"));
        EXPECT_TRUE(!oaiAlign.get("items").get("additionalProperties").asBool(true));
        EXPECT_TRUE(oaiAlign.get("items").get("properties").has("s") &&
                    oaiAlign.get("items").get("properties").has("t"));
        EXPECT_EQ(p4o.get("messages").asArray()[1].get("content").asArray()[1].get("image_url").get("detail").asString(),
                  std::string("low"));

        req.model = "gpt-5-mini";
        JsonValue p5 = buildOpenAiCompatiblePayload(req, CloudConnectorKind::OpenAiNative);
        EXPECT_EQ(p5.get("max_completion_tokens").asInt(), 512);
        EXPECT_TRUE(!p5.has("max_tokens") && !p5.has("temperature"));
        EXPECT_EQ(p5.get("reasoning_effort").asString(), std::string("minimal"));
        EXPECT_EQ(p5.get("response_format").get("type").asString(), std::string("json_schema"));
    }

    // 4d. DeepSeek Specialized payload (text-only strips images + reasoner handling + cache usage)
    {
        ChatCallRequest req;
        req.endpoint = "https://api.deepseek.com/v1/chat/completions";
        req.model = "deepseek-chat";
        req.systemPrompt = "sys";
        req.userText = "usr";
        req.jpegImage = &dummyJpeg; // Must be stripped!
        req.schema = AiJsonSchemaKind::HoverExplain;
        req.maxTokens = 512;

        JsonValue pDs = buildOpenAiCompatiblePayload(req, CloudConnectorKind::DeepSeek);
        EXPECT_TRUE(pDs.get("messages").asArray()[1].get("content").isString());
        EXPECT_EQ(pDs.get("response_format").get("type").asString(), std::string("json_object"));
        EXPECT_TRUE(!pDs.has("reasoning_effort"));

        req.model = "deepseek-reasoner";
        JsonValue pDsR = buildOpenAiCompatiblePayload(req, CloudConnectorKind::DeepSeek);
        EXPECT_TRUE(pDsR.get("max_tokens").asInt() >= 1024);
        EXPECT_TRUE(!pDsR.has("temperature") && !pDsR.has("response_format"));

        const std::string dsResp = R"({"choices":[{"message":{"content":"{\"ok\":true}"}}],"usage":{"prompt_tokens":100,"completion_tokens":20,"prompt_cache_hit_tokens":80}})";
        std::string txt, usage, err;
        bool trunc = false;
        std::string fin;
        EXPECT_TRUE(parseOpenAiChatResponse(dsResp, txt, usage, err, nullptr, &trunc, &fin));
        EXPECT_TRUE(!trunc);
        EXPECT_EQ(usage, std::string("in=100 out=20 cached=80"));

        const std::string oaiTruncResp = R"({"choices":[{"message":{"content":"{\"word\":\"x\""},"finish_reason":"length"}]})";
        EXPECT_TRUE(parseOpenAiChatResponse(oaiTruncResp, txt, usage, err, nullptr, &trunc, &fin));
        EXPECT_TRUE(trunc && fin == "length");

        // Local llama-server OpenAI endpoint gets json_schema grammar enforcement; generic cloud proxy uses json_object
        ChatCallRequest localReq;
        localReq.endpoint = "http://127.0.0.1:18080/v1/chat/completions";
        localReq.model = "qwen3.5-4b";
        localReq.userText = "usr";
        localReq.schema = AiJsonSchemaKind::HoverExplain;
        JsonValue pLoc = buildOpenAiCompatiblePayload(localReq, CloudConnectorKind::GenericOpenAi);
        EXPECT_EQ(pLoc.get("response_format").get("type").asString(), std::string("json_schema"));

        localReq.endpoint = "https://openrouter.ai/api/v1/chat/completions";
        JsonValue pOr = buildOpenAiCompatiblePayload(localReq, CloudConnectorKind::GenericOpenAi);
        EXPECT_EQ(pOr.get("response_format").get("type").asString(), std::string("json_object"));
    }

    // 5. Pool reset is safe even when called multiple times
    httpResetConnectionPool();
    httpResetConnectionPool();
}

void testStreamingSseAndThinkFilter() {
    using namespace ai_detail;

    // 1) ThinkTagStreamFilter split across awkward chunk boundaries + math '<' preserved
    {
        ThinkTagStreamFilter f;
        std::string out;
        auto emit = [&](const std::string& s) { out += s; };
        f.feed("<th", emit);
        f.feed("ink>internal reasoning\nmore</th", emit);
        f.feed("ink>\n\n  Hello ", emit);
        f.feed("x < y ", emit);
        f.feed("and <t", emit);
        f.feed("est>", emit);
        f.flush(emit);
        EXPECT_EQ(out, std::string("Hello x < y and <test>"));
    }

    // 2) OpenAI-compatible SSE stream split mid-line and mid-JSON + reasoning_content ignored + [DONE]
    {
        SseDeltaExtractor sse(CloudConnectorKind::GenericOpenAi);
        std::string out;
        auto onTxt = [&](const std::string& d) { out += d; };
        const std::string s1 =
            "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"secret\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"<thi\"}}]}\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"nk>hmm</think>\\n\\n\"}}]}\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\xE4\xBD\xA0\xE5\xA5\xBD";
        const std::string s2 =
            "\"}}]}\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\xEF\xBC\x8C\xE4\xB8\x96\xE7\x95\x8C\xE3\x80\x82\"}}]}\n"
            "data: [DONE]\n\n";
        sse.feed(s1.data(), s1.size(), onTxt);
        sse.feed(s2.data(), s2.size(), onTxt);
        sse.finish(onTxt);
        EXPECT_TRUE(sse.sawAnySseLine());
        EXPECT_EQ(out, std::string("\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE4\xB8\x96\xE7\x95\x8C\xE3\x80\x82"));
    }

    // 3) Gemini Native SSE stream + thought part skipped + URL builder
    {
        EXPECT_EQ(buildGeminiNativeStreamUrl("https://generativelanguage.googleapis.com/v1beta", "gemini-3.5-flash-lite"),
                  std::string("https://generativelanguage.googleapis.com/v1beta/models/gemini-3.5-flash-lite:streamGenerateContent?alt=sse"));

        SseDeltaExtractor sse(CloudConnectorKind::GeminiNative);
        std::string out;
        auto onTxt = [&](const std::string& d) { out += d; };
        const std::string chunk =
            "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"thinking...\",\"thought\":true},{\"text\":\"First \"}]}}]}\r\n\r\n"
            "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"paragraph.\"}]}}],\"usageMetadata\":{\"promptTokenCount\":120,\"candidatesTokenCount\":18}}\r\n\r\n";
        sse.feed(chunk.data(), chunk.size(), onTxt);
        sse.finish(onTxt);
        EXPECT_EQ(out, std::string("First paragraph."));
        EXPECT_TRUE(sse.usageSummary().find("in=120") != std::string::npos);
    }

    // 4) Non-SSE plain JSON fallback (server ignoring stream=true)
    {
        SseDeltaExtractor sse(CloudConnectorKind::GenericOpenAi);
        std::string out;
        auto onTxt = [&](const std::string& d) { out += d; };
        const std::string plain = R"({"choices":[{"message":{"content":"Fallback full translation."}}]})";
        sse.feed(plain.data(), plain.size(), onTxt);
        sse.finish(onTxt);
        EXPECT_TRUE(!sse.sawAnySseLine());
        EXPECT_EQ(out, std::string("Fallback full translation."));
    }
}
