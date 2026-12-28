#include "test_harness.h"
#include "test_net_mocks.h"
#include "test_ocr_fixtures.h"

#include "ai/ai_client.h"
#include "app/app_services.h"
#include "app/lookup_history.h"
#include "app/lookup_orchestrator.h"
#include "audio/tts_lang.h"
#include "capture/screen_capture.h"
#include "common/async_download.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/json_lite.h"
#include "common/updater.h"
#include "common/utf8.h"
#include "dict/dict_downloader.h"
#include "dict/dict_manager.h"
#include "dict/phonetic_utils.h"
#include "ocr/selectable_text_picker.h"
#include "ocr/sentence_extractor.h"
#include "platform/platform.h"
#include "ui/dict_view_model.h"
#include "ui/popup_layout.h"
#include "ui/word_highlight_core.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "ocr/win/uia_word_picker.h"
#include "ocr/win/winrt_ocr.h"
#include <windows.h>
#include <richedit.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::test_mock;

namespace {

MockHttpReply makeChatCompletionReply(const std::string& assistantContent) {
    JsonValue msg = JsonValue::object(), choice = JsonValue::object(), arr = JsonValue::array(), resp = JsonValue::object();
    msg["role"] = "assistant"; msg["content"] = assistantContent;
    choice["index"] = 0; choice["message"] = std::move(msg); choice["finish_reason"] = "stop";
    arr.push_back(std::move(choice)); resp["choices"] = std::move(arr);
    return MockHttpReply::json(200, resp.dump());
}

struct OrchestratorTestEnv {
    struct Popup final : IPopupPresenter {
        int offlineShows = 0, fallbackShows = 0, aiApplies = 0, anchorUpdates = 0, hides = 0;
        int speakCalls = 0, finishPendingCalls = 0;
        bool visible = false, pinned = false, aiPending = false, visionFallbackPending = false, lastOfflineAiPending = false;
        uint64_t reqId = 0;
        DictEntry dict;
        OcrHit ocrHit;
        AiExplainResult ai;
        RectI anchorWordRect{};
        CapturedImage capMeta;
        AppConfig activeCfg;
        std::string lastFinishError, lastSpokenText, lastSpokenLangHint;
        std::function<void(bool)> onVisChanged;

        void showOffline(uint64_t rId, const DictEntry& entry, const OcrHit& hit,
                const CapturedImage& capInfo, const AppConfig& cfg, bool pend) override {
            ++offlineShows; reqId = rId; visible = true; visionFallbackPending = false;
            aiPending = lastOfflineAiPending = pend; dict = entry; ocrHit = hit; ai = AiExplainResult{};
            anchorWordRect = hit.wordRect; capMeta = capInfo; activeCfg = cfg; lastFinishError.clear();
            if (onVisChanged) onVisChanged(true);
        }
        void showVisionFallbackPending(uint64_t rId, const CapturedImage& capInfo, const AppConfig& cfg) override {
            ++fallbackShows; reqId = rId; visible = visionFallbackPending = aiPending = true;
            dict = DictEntry{}; ocrHit = OcrHit{}; ai = AiExplainResult{}; anchorWordRect = {};
            capMeta = capInfo; activeCfg = cfg; lastFinishError.clear();
        }
        void applyAiResult(uint64_t rId, const AiExplainResult& aiRes, const DictEntry* correctedDict) override {
            ++aiApplies;
            if (rId != reqId && reqId != 0) return;
            reqId = rId; visionFallbackPending = false;
            if (!aiRes.isPartial) aiPending = false;
            ai = aiRes;
            if (correctedDict) dict = *correctedDict;
            else if (!aiRes.word.empty() && dict.headword.empty()) dict.headword = dict.queriedWord = aiRes.word;
        }
        void updateAiAlignments(uint64_t rId, const std::vector<WordAlignment>& al) override { if (rId == reqId) ai.alignments = al; }
        void updateAnchorWordRect(uint64_t rId, const RectI& r) override { ++anchorUpdates; if (rId == reqId || reqId == 0) anchorWordRect = r; }
        void finishAiPending(uint64_t rId, bool hideIfBlank, const std::string& err) override {
            ++finishPendingCalls; lastFinishError = err;
            if (rId != reqId && reqId != 0) return;
            aiPending = false;
            if (hideIfBlank && visionFallbackPending && !ai.ok) visible = false;
            visionFallbackPending = false;
        }
        void showParagraphPending(uint64_t, const RectI&, const CapturedImage&, const AppConfig&, const std::string&) override {}
        void appendParagraphStreamChunk(uint64_t, const std::string&) override {}
        void finishParagraphStream(uint64_t, bool, const std::string&, const std::string&) override {}
        void speakWord() override {
            ++speakCalls;
            lastSpokenText = dict.headword.empty() ? dict.queriedWord : dict.headword;
            const std::string& sent = !ai.sentence.text.empty() ? ai.sentence.text : ocrHit.sentence;
            lastSpokenLangHint = !ai.sourceLang.empty()
                ? ai.sourceLang : inferContextualSourceLanguage(lastSpokenText, sent, dict.phonetic, activeCfg.sourceLanguages);
        }
        ui::DictCardModel buildCardModel() const {
            return ui::buildDictCardModel(dict, activeCfg.targetLanguage, resolveUiLanguage(activeCfg.uiLanguage), {});
        }
        void hide() override {
            ++hides; const bool wasVis = visible; visible = pinned = false;
            if (wasVis && onVisChanged) onVisChanged(false);
        }
        bool isPinned() const override { return pinned; }
    };

    struct Highlight final : IWordHighlightPresenter {
        int showCount = 0, hideCount = 0, dismissCount = 0;
        uint64_t lastReqId = 0;
        RectI lastRect{};
        bool lastArmed = false, visible = false;
        void showWord(uint64_t rId, const RectI& wordRect, uint32_t, const RectI&,
                const WordBackdropStyle&, const WordContentSignature&, const WordHighlightAnchor&, float, bool armed) override {
            ++showCount; lastReqId = rId; lastRect = wordRect; lastArmed = armed; visible = !wordRect.empty();
        }
        bool promoteOrAcknowledgeArmed(uint64_t rId) override {
            if (visible && lastReqId == rId) { lastArmed = true; return true; }
            return false;
        }
        void cancelUnarmed(uint64_t rId) override { if (!lastArmed && (rId == 0 || lastReqId == rId)) { visible = false; lastRect = {}; } }
        void onPopupDismissed(bool) override { ++dismissCount; visible = lastArmed = false; }
        void hideImmediate() override { ++hideCount; visible = lastArmed = false; lastRect = {}; }
        bool isVisible() const override { return visible; }
        uint64_t activeRequestId() const override { return lastReqId; }
    };

    struct Capture final : IScreenCapture {
        CapturedImage canvas;
        bool shouldSucceed = true;
        std::atomic<int> captureCalls{ 0 };
        Capture() {
            canvas.width = 960; canvas.height = 240; canvas.dpi = 96;
            canvas.monitorRect = { 0, 0, 1920, 1080 }; canvas.workRect = { 0, 0, 1920, 1040 };
            canvas.context.surfaceKind = "window"; canvas.context.windowTitle = "Home / X";
            canvas.bgra.assign(static_cast<size_t>(canvas.width) * canvas.height * 4, 248);
        }
        bool captureAroundCursor(int cx, int cy, CapturedImage& out) override {
            captureCalls.fetch_add(1, std::memory_order_acq_rel);
            if (!shouldSucceed) return false;
            out = canvas; out.cursorX = cx; out.cursorY = cy;
            return out.valid();
        }
        bool captureRegion(const RectI& rc, CapturedImage& out) override {
            if (!shouldSucceed) return false;
            out = canvas; out.cursorX = (rc.left + rc.right) / 2; out.cursorY = (rc.top + rc.bottom) / 2;
            return out.valid();
        }
        void invalidate() override {}
    };

    struct Ocr final : IOcrEngine {
        std::function<OcrHit(const CapturedImage&, const WordExistsFn&, const OcrPickupOptions&)> fn;
        OcrHit recognizeAtCursor(const CapturedImage& img, const WordExistsFn& kw, const OcrPickupOptions& opts) override {
            if (fn) return fn(img, kw, opts);
            OcrHit h; h.found = true; h.word = "hover";
            h.wordRect = { img.cursorX - 20, img.cursorY - 10, img.cursorX + 20, img.cursorY + 10 };
            return h;
        }
        std::string recognizeRegionText(const CapturedImage&, const OcrPickupOptions&) override { return {}; }
    };

    Capture capture; Ocr ocr; DictManager dictMgr; LookupHistoryStore history{ 64 };
    Popup popup; Highlight highlight; LookupOrchestrator orch; AppConfig cfg;
    bool captionFrozen = false;
    std::mutex evMu; std::condition_variable evCv; std::deque<UiEvent> events;

    void attachAll(IOcrEngine* customOcr = nullptr,
            std::function<bool(int, int, OcrHit&)> directFn = {},
            std::function<bool(const AppConfig&, const std::atomic<bool>*, std::shared_ptr<void>&, std::string&)> prepFn = {}) {
        popup.onVisChanged = [this](bool vis) { if (!vis) orch.notifyPopupHidden(); };
        LookupOrchestrator::Deps deps;
        deps.capture = &capture; deps.ocr = customOcr ? customOcr : &ocr; deps.dictMgr = &dictMgr;
        deps.popup = &popup; deps.wordHighlight = &highlight; deps.cfg = &cfg;
        deps.postUiEvent = [this](UiEvent ev) {
            { std::lock_guard<std::mutex> lk(evMu); events.push_back(std::move(ev)); }
            evCv.notify_all();
        };
        deps.onHistoryOffline = [this](uint64_t rId, const OcrHit& h, const DictEntry& e) { history.recordHoverOffline(rId, h, e, cfg.targetLanguage); };
        deps.onHistoryAi = [this](uint64_t rId, const AiExplainResult& a, const DictEntry* cd) { history.updateHoverAi(rId, a, cd, cfg.targetLanguage); };
        deps.onHistoryAlignments = [this](uint64_t rId, const std::vector<WordAlignment>& al) { history.updateHoverAlignments(rId, al); };
        deps.prepareLocalAi = std::move(prepFn);
        deps.resolveDirectHit = std::move(directFn);
        deps.onCaptionHoverFreeze = [this](bool frozen) { captionFrozen = frozen; };
        orch.attach(std::move(deps));
    }

    void drainEvents() {
        std::deque<UiEvent> batch;
        { std::lock_guard<std::mutex> lk(evMu); batch.swap(events); }
        for (auto& ev : batch) {
            if (ev.kind == UiEvent::Kind::OfflineReady) orch.handleOfflineReady(std::move(ev.offline));
            else if (ev.kind == UiEvent::Kind::LookupMissed) orch.handleLookupMissed(ev.requestId, ev.flag);
            else if (ev.kind == UiEvent::Kind::AiResult) orch.handleAiResult(std::move(ev.ai));
            else if (ev.kind == UiEvent::Kind::AiAlignments) orch.handleAiAlignments(ev.requestId, std::move(ev.alignments));
            else if (ev.kind == UiEvent::Kind::AiDone) orch.handleAiDone(ev.requestId, ev.flag, ev.text);
        }
    }

    bool waitUntil(const std::function<bool()>& pred, int timeoutMs = 3000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
#ifdef _WIN32
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
#endif
            drainEvents();
            if (pred()) return true;
            std::unique_lock<std::mutex> lk(evMu);
            evCv.wait_for(lk, std::chrono::milliseconds(5), [&]() { return !events.empty(); });
        }
        drainEvents();
        return pred();
    }
};

struct SyntheticDirectLayout {
    std::vector<uint32_t> cps;
    std::vector<RectI> cpRects;
    int cursorX = 0, cursorY = 0;
    size_t caretIdx = 0;

    void build(const std::string& doc, const std::string& targetSub, size_t subOff = 0) {
        cps.clear(); cpRects.clear();
        std::vector<size_t> byteOffs;
        for (size_t pos = 0; pos < doc.size(); ) { byteOffs.push_back(pos); cps.push_back(decodeUtf8Codepoint(doc, pos)); }
        byteOffs.push_back(doc.size());
        cpRects.resize(cps.size());
        int x = 100, y = 80;
        for (size_t i = 0; i < cps.size(); ++i) {
            if (cps[i] == '\n') { cpRects[i] = { x, y, x + 2, y + 22 }; x = 100; y += 30; continue; }
            const int w = isEastAsianWideCp(cps[i]) ? 20 : 10;
            cpRects[i] = { x, y, x + w, y + 22 }; x += w;
        }
        const size_t bPos = doc.find(targetSub);
        size_t targetIdx = 0;
        for (size_t i = 0; i + 1 < byteOffs.size(); ++i) if (byteOffs[i] == bPos) { targetIdx = i + subOff; break; }
        cursorX = (cpRects[targetIdx].left + cpRects[targetIdx].right) / 2;
        cursorY = (cpRects[targetIdx].top + cpRects[targetIdx].bottom) / 2;
        caretIdx = targetIdx;
    }

    OcrHit pick(const WordExistsFn& kw, const OcrPickupOptions& opts) const {
        return resolveSelectableTextHit(cps, caretIdx, cursorX, cursorY, 96, kw, opts,
            [this](size_t s, size_t e, RectI& out) -> bool {
                if (s >= e || e > cpRects.size()) return false;
                out = cpRects[s];
                for (size_t k = s + 1; k < e; ++k) {
                    out.left = std::min(out.left, cpRects[k].left); out.top = std::min(out.top, cpRects[k].top);
                    out.right = std::max(out.right, cpRects[k].right); out.bottom = std::max(out.bottom, cpRects[k].bottom);
                }
                return true;
            });
    }
};

std::unique_ptr<OfflinePayload> makeOffPayload(uint64_t reqId, const char* word, RectI rect, bool aiPend, bool visPend = false) {
    auto p = std::make_unique<OfflinePayload>();
    p->requestId = reqId; p->aiPending = aiPend; p->isVisionFallbackPending = visPend;
    p->capInfo.dpi = 96;
    if (word && word[0] != '\0') { p->ocrHit.found = true; p->ocrHit.word = p->entry.headword = word; p->ocrHit.wordRect = rect; }
    return p;
}

std::unique_ptr<AiPayload> makeAiPayload(uint64_t reqId, const char* word, RectI hlRect, bool replaced, bool partial = false) {
    auto p = std::make_unique<AiPayload>();
    p->requestId = reqId; p->result.ok = true; p->result.isPartial = partial; p->result.word = word;
    if (!partial && word[0] != '\0') { p->hasCorrectedDict = true; p->headwordReplaced = replaced; p->correctedDict.headword = word; }
    if (!hlRect.empty()) { p->hasWordHighlightUpdate = true; p->wordRect = hlRect; p->dpi = 96; }
    return p;
}

} // namespace

void testLookupHistoryStoreAndAsyncPersistence() {
    LookupHistoryStore store(5);
    EXPECT_TRUE(LookupHistoryStore::areSentencesSimilar(
        "黑人发言，不知道怎么找来的，大家大喊Juestic！被轰下去了。",
        "不知道怎么找来的，大家大喊 Juestic！被轰下去了。"));
    EXPECT_FALSE(LookupHistoryStore::areSentencesSimilar(
        "The ephemeral beauty of cherry blossoms fades within days.",
        "Ephemeral ports are allocated dynamically by the OS."));
    EXPECT_TRUE(LookupHistoryStore::areMeaningsSimilar(
        "位阻的；空间位阻的（生物物理学中指分子因空间体积限制而产生的饱和效应）",
        "位阻的；空间阻碍的（此处指由于空间位阻引起的抑制作用）"));
    EXPECT_FALSE(LookupHistoryStore::areMeaningsSimilar("开始游戏（游戏主菜单）", "播放（音乐播放器）"));

    OcrHit hit1;
    hit1.found = hit1.hasSentenceContext = true; hit1.word = "ephemeral";
    hit1.sentence = "The ephemeral beauty of cherry blossoms fades within days.";
    DictEntry de1; de1.found = true; de1.headword = "ephemeral"; de1.senses.push_back({ "adj.", "短暂的", "short-lived" });

    const uint64_t id1 = store.recordHoverOffline(101, hit1, de1, "Simplified Chinese", 1700000000000LL);
    EXPECT_TRUE(id1 != 0 && store.size() == 1 && !store.findById(id1)->hasAi);

    AiExplainResult ai1;
    ai1.ok = true; ai1.word = "ephemeral"; ai1.contextMeaning = "转瞬即逝的";
    ai1.sentence = highlightWordInSentence(hit1.sentence, "ephemeral");
    ai1.translation = parseHighlightMarkers("樱花[[转瞬即逝]]的美在几天内消逝。");
    EXPECT_EQ(store.updateHoverAi(101, ai1, &de1, "Simplified Chinese", 1700000001000LL), id1);
    EXPECT_EQ(store.findById(id1)->lookupCount, 1);
    EXPECT_EQ(store.updateHoverAlignments(101, resolveWordAlignments(ai1.sentence, ai1.translation, { { "ephemeral", "转瞬即逝" } })), id1);
    EXPECT_EQ(store.findById(id1)->ai.alignments.size(), static_cast<size_t>(1));

    EXPECT_EQ(store.recordHoverOffline(102, hit1, de1, "Simplified Chinese", 1700000005000LL), id1);
    EXPECT_TRUE(store.findById(id1)->lookupCount == 2 && store.findById(id1)->contexts.size() == 1);

    OcrHit hit2 = hit1;
    hit2.word = "Ephemeral"; hit2.sentence = "Ephemeral ports are allocated dynamically by the OS.";
    EXPECT_EQ(store.recordHoverOffline(103, hit2, de1, "Simplified Chinese", 1700000010000LL), id1);
    AiExplainResult ai2;
    ai2.ok = true; ai2.word = "Ephemeral"; ai2.contextMeaning = "临时端口的";
    ai2.sentence = highlightWordInSentence(hit2.sentence, "Ephemeral");
    EXPECT_EQ(store.updateHoverAi(103, ai2, &de1, "Simplified Chinese", 1700000011000LL), id1);
    EXPECT_TRUE(store.findById(id1)->lookupCount == 3 && store.findById(id1)->contexts.size() == 2);
    EXPECT_EQ(store.findById(id1)->contexts[0].ai.contextMeaning, ai2.contextMeaning);
    EXPECT_EQ(store.findById(id1)->contexts[1].ai.contextMeaning, ai1.contextMeaning);

    OcrHit hitTypo;
    hitTypo.found = hitTypo.hasSentenceContext = true; hitTypo.word = "Juestic";
    hitTypo.sentence = "Everyone shouted Juestic in the hall.";
    DictEntry deMiss; deMiss.found = false; deMiss.headword = "Juestic";
    const uint64_t tmpTypoId = store.recordHoverOffline(105, hitTypo, deMiss, "Simplified Chinese", 1700000015000LL);
    DictEntry deJustice; deJustice.found = true; deJustice.headword = "justice"; deJustice.typoOriginal = "Juestic";
    AiExplainResult aiTypo;
    aiTypo.ok = true; aiTypo.word = "justice"; aiTypo.typoOf = "Juestic"; aiTypo.contextMeaning = "正义";
    aiTypo.sentence = highlightWordInSentence(hitTypo.sentence, "Juestic");
    const uint64_t fixedId = store.updateHoverAi(105, aiTypo, &deJustice, "Simplified Chinese", 1700000016000LL);
    EXPECT_TRUE(fixedId != 0 && store.findById(tmpTypoId) == nullptr && store.items()[0].query == "justice" && store.items()[0].ai.typoOf.empty());

    AiExplainResult aiVis; aiVis.ok = true; aiVis.word = "神经网络"; aiVis.contextMeaning = "neural network";
    EXPECT_TRUE(store.updateHoverAi(104, aiVis, nullptr, "English", 1700000020000LL) != 0);

    const uint64_t idMan = store.recordManualSearch(201, "resilient", false, nullptr, "Simplified Chinese", 1700000030000LL);
    AiExplainResult aiMan; aiMan.ok = true; aiMan.word = "resilient"; aiMan.contextMeaning = "有韧性的";
    EXPECT_EQ(store.updateManualAi(201, aiMan, nullptr, "Simplified Chinese"), idMan);

    DictEntry deHomeoMiss; deHomeoMiss.found = false; deHomeoMiss.headword = "homeostacis";
    DictEntry deHomeo; deHomeo.found = true; deHomeo.headword = "homeostasis"; deHomeo.typoOriginal = "homeostacis";
    const uint64_t tmpManId = store.recordManualSearch(205, "homeostacis", false, &deHomeoMiss, "Simplified Chinese", 1700000035000LL);
    AiExplainResult aiHomeo; aiHomeo.ok = true; aiHomeo.word = "homeostasis"; aiHomeo.typoOf = "homeostacis"; aiHomeo.contextMeaning = "稳态";
    const uint64_t fixedManId = store.updateManualAi(205, aiHomeo, &deHomeo, "Simplified Chinese");
    EXPECT_TRUE(fixedManId != 0 && store.findById(tmpManId) == nullptr && store.items()[0].query == "homeostasis");

    const std::string histPath = wideToUtf8(tempTestDirW() + L"hoverdict_history_test.json");
    EXPECT_TRUE(store.saveToFile(histPath));
    LookupHistoryStore loaded(5);
    EXPECT_TRUE(loaded.loadFromFile(histPath) && loaded.size() == 5 && loaded.removeById(fixedId) && loaded.size() == 4);
    loaded.clear();
    EXPECT_TRUE(loaded.empty());
    removeFileIfExistsUtf8(histPath);

    JsonValue legacyV1;
    EXPECT_TRUE(JsonValue::parse(
        R"({"version":1,"items":[)"
        R"({"id":68,"query":"steric","origin":"hover","timestampMs":2000,"sourceSentence":"Up to steric saturation in PSD.","ai":{"ok":true,"word":"steric","contextMeaning":"位阻的；空间位阻的（饱和效应）","sentence":{"text":"Up to steric saturation in PSD."}}},)"
        R"({"id":47,"query":"Steric","origin":"hover","timestampMs":1000,"ai":{"ok":true,"word":"Steric","contextMeaning":"位阻的；空间阻碍的（抑制作用）"}},)"
        R"({"id":51,"query":"Play","origin":"hover","timestampMs":4000,"sourceSentence":"Children play outside after school.","ai":{"ok":true,"word":"play","contextMeaning":"玩耍；嬉戏","sentence":{"text":"Children play outside after school."}}},)"
        R"({"id":50,"query":"Play","origin":"hover","timestampMs":3000,"ai":{"ok":true,"word":"Play","contextMeaning":"开始游戏（游戏主菜单按钮）"}}]})",
        legacyV1));
    LookupHistoryStore migrated(10);
    EXPECT_TRUE(migrated.deserializeFromJson(legacyV1) && migrated.size() == 2);
    EXPECT_TRUE(migrated.items()[0].contexts.size() == 1 && migrated.items()[1].contexts.size() == 2);

    // Multi-observer slot isolation, atomic config save, and AppServices helpers + async history persistence
    struct TestSnap { int progress = 0; };
    AsyncDownloadSlot<TestSnap> slot;
    int n1 = 0, n2 = 0;
    const uint64_t t1 = slot.addObserver([&](const TestSnap&) { ++n1; });
    const uint64_t t2 = slot.addObserver([&](const TestSnap&) { ++n2; });
    slot.update([](TestSnap& s) { s.progress = 50; });
    slot.removeObserver(t2);
    slot.update([](TestSnap& s) { s.progress = 100; });
    EXPECT_TRUE(n1 == 2 && n2 == 1);
    slot.removeObserver(t1);

    const std::wstring atomicCfgPath = tempTestDirW() + L"hoverdict_atomic_cfg.json";
    AppConfig cfgA; cfgA.holdMs = 315; cfgA.targetLanguage = "Japanese";
    EXPECT_TRUE(saveConfig(atomicCfgPath, cfgA) && !fileExistsW(atomicCfgPath + L".tmp"));
    removeFileIfExistsW(atomicCfgPath);

    AppConfig gCfg;
    gCfg.ai.managedLlama.modelPath = "models/Qwen3-VL.gguf"; gCfg.ai.activeTranslateModelId = "hunyuan-mt-7b";
    ActiveModelsGuard guard; guard.update(gCfg);
    InstalledModel m1; m1.modelPath = "MODELS/qwen3-vl.gguf";
    InstalledModel m2; m2.id = "hunyuan-mt-7b";
    InstalledModel m3; m3.id = "other";
    EXPECT_TRUE(guard.matches(m1) && guard.matches(m2) && !guard.matches(m3));

    HistoryUiSyncGate gate;
    EXPECT_TRUE(gate.requestUpdate(10, true, false, false, false));
    gate.setPopupVisible(true);
    EXPECT_TRUE(!gate.requestUpdate(11, true, true, true, false) && !gate.requestUpdate(12, false, true, true, false));
    uint64_t flushId = 0; bool flushScroll = false;
    gate.setPopupVisible(false);
    EXPECT_FALSE(gate.takePendingIfReady(true, false, true, flushId, flushScroll));
    EXPECT_TRUE(gate.takePendingIfReady(true, false, false, flushId, flushScroll) && flushId == 12 && flushScroll);

    AppConfig aiCfg; aiCfg.ai.enabled = false; aiCfg.ai.provider = "off";
    EXPECT_FALSE(formatLocalizedAiStatus(aiCfg).ready);
    aiCfg.ai.enabled = true; aiCfg.ai.provider = "cloud_api";
    aiCfg.ai.cloudEndpoint = "https://api.openai.com/v1/chat/completions";
    aiCfg.ai.cloudModel = "gpt-4o-mini"; aiCfg.ai.cloudApiKey = "sk-test";
    EXPECT_TRUE(formatLocalizedAiStatus(aiCfg).ready);

    const std::string coalescedPath = wideToUtf8(tempTestDirW() + L"hoverdict_coalesced_hist.json");
    removeFileIfExistsUtf8(coalescedPath);
    {
        AppServices svcOff;
        svcOff.setHistoryEnabled(false); svcOff.initHistoryPath(coalescedPath, false);
        EXPECT_EQ(svcOff.recordManualSearch(1, "ignored", false, nullptr, "English"), static_cast<uint64_t>(0));
        svcOff.shutdownCore(true);
        EXPECT_FALSE(fileExistsUtf8(coalescedPath));

        AppServices svc;
        svc.setHistoryEnabled(true); svc.initHistoryPath(coalescedPath, false); svc.startWorkers();
        for (int i = 0; i < 12; ++i) svc.recordManualSearch(static_cast<uint64_t>(500 + i), "word_" + std::to_string(i % 6), false, nullptr, "English");
        svc.shutdownCore(false);
    }
    EXPECT_TRUE(fileExistsUtf8(coalescedPath) && !fileExistsUtf8(coalescedPath + ".tmp"));
    AppServices svcReload;
    svcReload.setHistoryEnabled(true); svcReload.initHistoryPath(coalescedPath, true);
    EXPECT_TRUE(svcReload.history().size() == 6 && svcReload.history().items()[0].lookupCount == 2);
    svcReload.setHistoryEnabled(false);
    EXPECT_TRUE(svcReload.history().empty());
    svcReload.setHistoryEnabled(true);
    EXPECT_EQ(svcReload.history().size(), static_cast<size_t>(6));
    svcReload.shutdownCore(false);
    removeFileIfExistsUtf8(coalescedPath);
}

void testLookupOrchestratorStateMachineInvariants() {
    // 1. Deterministic state machine Steps A-G
    {
        OrchestratorTestEnv env;
        env.cfg.highlightPickedWord = true; env.cfg.holdMs = 200;
        env.attachAll();

        env.orch.onHoldTriggeredAt(200, 150); // reqId = 1
        env.orch.handleOfflineReady(makeOffPayload(1, "", {}, true, true));
        EXPECT_TRUE(env.popup.fallbackShows == 1 && env.highlight.showCount == 0 && !env.highlight.visible);

        const RectI llmRect{ 170, 140, 232, 160 };
        env.orch.handleAiResult(makeAiPayload(1, "resilient", llmRect, true));
        EXPECT_TRUE(env.highlight.showCount == 1 && env.highlight.visible && env.highlight.lastArmed);
        EXPECT_EQ(env.popup.anchorWordRect.left, llmRect.left);

        env.orch.onPopupDismissed(true); // reqId -> 2
        EXPECT_FALSE(env.highlight.visible);
        env.orch.handleAiResult(makeAiPayload(1, "resilient", llmRect, true));
        EXPECT_TRUE(env.highlight.showCount == 1 && !env.highlight.visible);

        env.orch.beginPrefetchAt(300, 220); // reqId = 3
        env.orch.handleOfflineReady(makeOffPayload(3, "", {}, true, true));
        env.orch.handleAiResult(makeAiPayload(3, "Play", { 276, 210, 328, 230 }, false));
        EXPECT_EQ(env.highlight.showCount, 1);
        env.orch.onHoldTriggeredAt(300, 220);
        EXPECT_TRUE(env.highlight.showCount == 2 && !env.popup.lastOfflineAiPending && env.popup.ocrHit.word == "Play");

        env.cfg.autoReadOnHover = true; env.popup.speakCalls = 0;
        env.orch.beginPrefetchAt(400, 260); // reqId = 4
        env.orch.handleOfflineReady(makeOffPayload(4, "Juestic", { 385, 250, 425, 270 }, true));
        env.orch.handleAiResult(makeAiPayload(4, "justice", {}, true));
        env.orch.onHoldTriggeredAt(400, 260);
        EXPECT_EQ(env.popup.speakCalls, 1);
        env.cfg.autoReadOnHover = false;

        env.popup.finishPendingCalls = 0;
        env.orch.beginPrefetchAt(420, 280); // reqId = 5
        env.orch.handleOfflineReady(makeOffPayload(5, "ephemeral", { 400, 270, 460, 290 }, true));
        env.orch.handleAiResult(makeAiPayload(5, "ephemeral", {}, false, /*partial=*/true));
        env.orch.handleAiDone(5, false, "Stream interrupted");
        env.orch.onHoldTriggeredAt(420, 280);
        EXPECT_TRUE(env.popup.finishPendingCalls == 1 && env.popup.lastFinishError == "Stream interrupted");

        env.orch.beginPrefetchAt(500, 300); // reqId = 6
        env.orch.handleOfflineReady(makeOffPayload(6, "window", { 480, 290, 530, 310 }, false));
        EXPECT_TRUE(env.highlight.visible && !env.highlight.lastArmed);
        env.orch.onPopupDismissed(false);
        EXPECT_TRUE(env.highlight.visible && !env.highlight.lastArmed);
        const int prevShows = env.popup.offlineShows;
        env.orch.onHoldTriggeredAt(500, 300);
        EXPECT_EQ(env.popup.offlineShows, prevShows + 1);
        env.orch.onPopupDismissed(true);
        EXPECT_FALSE(env.highlight.visible);
    }

    // 2. Step H: Live worker gates prepareLocalAi behind hold confirmation
    {
        OrchestratorTestEnv env;
        env.cfg.highlightPickedWord = env.cfg.ai.enabled = true;
        env.cfg.ai.provider = "builtin_local"; env.cfg.ai.model = "qwen3.5-4b";
        env.cfg.ai.managedLlama.modelPath = "models/fake.gguf";
        std::atomic<int> prepareCalls{ 0 };
        env.attachAll(nullptr, {}, [&](const AppConfig&, const std::atomic<bool>*, std::shared_ptr<void>&, std::string& err) {
            prepareCalls.fetch_add(1, std::memory_order_acq_rel); err = "aborted"; return false;
        });
        env.orch.start();
        env.orch.beginPrefetchAt(200, 200);
        EXPECT_TRUE(env.waitUntil([&]() { return env.highlight.visible; }));
        EXPECT_EQ(prepareCalls.load(std::memory_order_acquire), 0);
        env.orch.cancelPrefetch();
        env.orch.stop();
        EXPECT_EQ(prepareCalls.load(std::memory_order_acquire), 0);
    }

    // 3. Live Caption direct hit (zero screen capture) + pinning & notifyPopupHidden
    {
        OrchestratorTestEnv env;
        env.capture.shouldSucceed = env.cfg.ai.enabled = false;
        env.cfg.ai.provider = "off";
        env.attachAll(nullptr, [](int cx, int cy, OcrHit& outHit) {
            outHit.found = outHit.hasSentenceContext = true;
            outHit.rawToken = outHit.word = "ephemeral";
            outHit.sentence = "Live caption ephemeral subtitle.";
            outHit.wordRect = { cx - 20, cy - 8, cx + 20, cy + 8 };
            return true;
        });
        env.orch.start();
        env.orch.onHoldTriggeredAt(400, 300);
        EXPECT_TRUE(env.captionFrozen && env.waitUntil([&]() { return env.popup.visible; }));
        EXPECT_TRUE(env.popup.ocrHit.word == "ephemeral" && env.capture.captureCalls.load(std::memory_order_acquire) == 0);
        env.popup.pinned = true;
        env.orch.onPopupDismissed(false);
        EXPECT_TRUE(env.popup.visible && env.captionFrozen);
        env.popup.hide();
        EXPECT_TRUE(!env.popup.visible && !env.captionFrozen);
        env.orch.stop();
    }

    // 4. Rapid re-hover superseding cancellation with RequestGate + DictManager containsWord vs lookup equivalence
    {
        RequestGate gate1;
        TestHttpMockServer server;
        EXPECT_TRUE(server.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.body.find("ephemeral") != std::string::npos) {
                gate1.enter();
                return makeChatCompletionReply(R"({"word":"ephemeral","context_meaning":"STALE","in_sentence":false})");
            }
            return makeChatCompletionReply(R"({"word":"ubiquitous","context_meaning":"无处不在的","in_sentence":false})");
        }));

        OrchestratorTestEnv env;
        env.cfg.ai.enabled = true; env.cfg.ai.provider = "external_local";
        env.cfg.ai.externalEndpoint = server.baseUrl() + "/v1/chat/completions";
        env.cfg.ai.externalModel = "qwen3.5-4b"; env.cfg.ai.externalVisionEnabled = false;
        env.ocr.fn = [](const CapturedImage& img, const WordExistsFn&, const OcrPickupOptions&) {
            OcrHit h; h.found = true;
            h.word = (img.cursorX < 300) ? "ephemeral" : "ubiquitous";
            h.wordRect = { img.cursorX - 20, img.cursorY - 10, img.cursorX + 20, img.cursorY + 10 };
            return h;
        };
        env.attachAll();
        env.orch.start();
        env.orch.onHoldTriggeredAt(200, 150);
        EXPECT_TRUE(gate1.waitEntered(1));
        env.orch.onHoldTriggeredAt(450, 150);
        gate1.release();
        EXPECT_TRUE(env.waitUntil([&]() { return env.popup.visible && !env.popup.aiPending && env.popup.ai.word == "ubiquitous"; }));
        EXPECT_EQ(env.popup.ai.contextMeaning, std::string("无处不在的"));
        env.orch.stop();
        server.stop();

        const std::wstring eqDictPath = tempTestDirW() + L"hoverdict_equiv_test.hdict";
        std::string err;
        EXPECT_TRUE(writeHdictFile(eqDictPath, "EquivTest", {
            { "ephemeral", "ephemeral", "ɪˈfemərəl", "gre", "", "adj. 短暂的", "short-lived" },
            { "run", "run", "rʌn", "cet4", "", "v. 跑", "run" },
            { "analysis", "analysis", "əˈnæləsɪs", "cet4", "", "n. 分析", "analysis" },
            { "intelligence", "intelligence", "ɪnˈtel", "cet4", "", "n. 智力", "intelligence" },
            { "wellknown", "wellknown", "", "", "", "adj. 著名的", "well-known" },
            { "öğrenmek", "öğrenmek", "", "", "", "v. 学习", "learn" },
            { "ışık", "ışık", "", "", "", "n. 光", "light" },
            { "ελλάδα", "Ελλάδα", "", "", "", "n. 希腊", "Greece" },
            { "神经网络", "神经网络", "shén jīng", "", "", "n. 神经网络", "neural network" },
        }, err));
        DictManager dm;
        dm.loadFromPaths({ wideToUtf8(eqDictPath) });
        const std::pair<const char*, bool> probes[] = {
            { "ephemeral", true }, { "EPHEMERAL", true }, { "running", true }, { "analyses", true },
            { "L'intelligence", true }, { "run's", true }, { "well-known", true },
            { "Öğrenmek", true }, { "Işık", true }, { "ΕΛΛΆΔΑ", true }, { "神经网络", true },
            { "Juestic", false }, { "nonexistenttoken", false }
        };
        for (const auto& [word, expectFound] : probes) {
            EXPECT_EQ(dm.containsWord(word), expectFound);
            EXPECT_EQ(dm.lookup(word).found, expectFound);
        }
        dm.loadFromPaths({});
        removeFileIfExistsW(eqDictPath);
    }
}

void testHoverLookupPipelineEndToEndJourneys() {
    EXPECT_TRUE(translationHasUntranslatedSourceLeak("お医者さんが入ってきて注射だと察した猫", "猫が「兽医来了，是注射」だと察した。", "Simplified Chinese"));
    EXPECT_TRUE(translationHasUntranslatedSourceLeak("오늘 기자회견에서 상황을 설명했다.", "今天在 기자회견에서 解释了情况。", "Simplified Chinese"));
    EXPECT_TRUE(translationHasUntranslatedSourceLeak("Japonca öğrenmeye çalışıyorum ve bu çocukların ayrı bir kelimesi var.", "Japonca learning çalışıyorum and these çocukların ayrı bir word var.", "English"));
    EXPECT_FALSE(translationHasUntranslatedSourceLeak("お医者さんが入ってきて注射だと察した猫", "猫察觉到兽医进来了，是要打针。", "Simplified Chinese"));
    EXPECT_FALSE(translationHasUntranslatedSourceLeak("女の中国人：熊猫妹(xióng māo mèi,パンダの女の子)", "中国女性：熊猫妹(xióng māo mèi，熊猫女孩)", "Simplified Chinese"));
    EXPECT_FALSE(translationHasUntranslatedSourceLeak("We met at a quiet café near the station.", "我们在车站附近一家安静的 café 见面。", "Simplified Chinese"));
    EXPECT_EQ(resolveTtsLanguage("點開設定視窗調整醫藥與字型", "").bcp47, std::string("zh-TW"));
    EXPECT_EQ(resolveTtsLanguage("点开设置窗口调整医药与字体", "").bcp47, std::string("zh-CN"));
    EXPECT_EQ(parseHighlightMarkers("お [[医者]] さんが入ってきて").text, std::string("お医者さんが入ってきて"));
    EXPECT_TRUE(normalizePhoneticForWord("çocukların", "çocuk-lar-ın").empty());

    const std::wstring dictPath = tempTestDirW() + L"hoverdict_e2e_journeys.hdict";
    std::string dictErr;
    EXPECT_TRUE(writeHdictFile(dictPath, "CC-CEDICT", {
        { "h", "H", "eɪtʃ", "", "", "[计] 硬件", "H" },     { "the", "the", "ðə", "gk", "", "art. 这；那", "the" },
        { "justice", "justice", "ˈdʒʌstɪs", "cet4", "", "n. 正义；公平", "justice" },
        { "医", "医", "yi1", "", "", "n. 医生；医学", "doctor" }, { "注射", "注射", "zhu4 she4", "", "", "v. 注射；打针", "inject" },
        { "警戒", "警戒", "jing3 jie4", "", "", "v. 警戒；防备", "warn" }, { "美人", "美人", "mei3 ren2", "", "", "n. 美人；美女", "beauty" },
    }, dictErr));

    TestHttpMockServer server;
    EXPECT_TRUE(server.start([](const RecordedHttpRequest&) { return makeChatCompletionReply("{}"); }));

    OrchestratorTestEnv env;
    env.dictMgr.loadFromPaths({ wideToUtf8(dictPath) });
    env.cfg.uiLanguage = "zh-Hans"; env.cfg.targetLanguage = "Simplified Chinese";
    env.cfg.highlightPickedWord = env.cfg.ai.enabled = env.cfg.ai.externalVisionEnabled = true;
    env.cfg.ai.provider = "external_local";
    env.cfg.ai.externalEndpoint = server.baseUrl() + "/v1/chat/completions";
    env.cfg.ai.externalModel = "qwen3.5-4b-vision";

    SyntheticDirectLayout layout;
    env.ocr.fn = [&](const CapturedImage&, const WordExistsFn& kw, const OcrPickupOptions& opts) { return layout.pick(kw, opts); };
    env.attachAll();
    env.orch.start();

    struct JourneySpec {
        const char* doc; const char* hoverSub; size_t hoverOff; bool englishOnlyCfg;
        const char* stage1Json; const char* mtRecoveryReply; const char* alignJson;
        const char* expectHeadword; const char* expectTypoOrig; const char* expectBcp47;
        int expectHighlightW; size_t minAligns;
    };
    const JourneySpec journeys[] = {
        { "可愛い猫速報 7時間前\n翻訳を表示\nお医者さんが入ってきて\n注射だと察した猫", "医", 0, false,
          R"({"word":"お医者","lang":"ja","phonetic":"おいしゃ","lemma":"","dict_def":"n. 兽医","context_meaning":"兽医","in_sentence":true,"sentence":"[[お医者]]さんが入ってきて注射だと察した猫","translation":"猫が「[[兽医]]来了，是注射」だと察した。","highlight_in_translation":"兽医"})",
          "猫察觉到[[兽医]]进来了，是要打针。", R"({"a":[{"s":"お医者","t":"兽医"},{"s":"入ってきて","t":"进来了"},{"s":"注射","t":"打针"},{"s":"猫","t":"猫"}]})", "お医者", "", "ja-JP", 60, 3 },
        { "可愛い猫速報 7時間前\n翻訳を表示\nお医者さんが入ってきて\n注射だと察した猫", "注射", 0, false,
          R"({"word":"注射","lang":"","phonetic":"zhù shè","lemma":"","dict_def":"v. 打针","context_meaning":"打针","in_sentence":true,"sentence":"お医者さんが入ってきて[[注射]]だと察した猫","translation":"猫察觉到兽医进来是要[[打针]]。","highlight_in_translation":"打针"})",
          "", R"({"a":[{"s":"お医者","t":"兽医"},{"s":"注射","t":"打针"},{"s":"猫","t":"猫"}]})", "注射", "", "ja-JP", 40, 2 },
        { "SpaceX株主 @hirosan1911 · 19h\nShow translation\nこういう一見するとすぐに美人とわかるのは明らかに罠だとわかるので警戒\nされるようで\n本当にどこにでもいるような素朴な人があてがわれる", "警戒", 0, true,
          R"({"word":"警戒","lang":"ja","phonetic":"けいかい","lemma":"","dict_def":"n./v. 警惕","context_meaning":"警惕","in_sentence":true,"sentence":"こういう一見するとすぐに美人とわかるのは明らかに罠だとわかるので[[警戒]]されるようで本当にどこにでもいるような素朴な人があてがわれる","translation":"这种一眼就能认出是美女的明显是陷阱，容易引起[[警惕]]，所以会安排随处可见的朴素之人。","highlight_in_translation":"警惕"})",
          "", R"({"a":[{"s":"美人","t":"美女"},{"s":"罠","t":"陷阱"},{"s":"警戒","t":"警惕"}]})", "警戒", "", "ja-JP", 40, 2 },
        { "바둑뉴스 @baduk_kr · 3h\nShow translation\n바둑언어는 통해서 한국인의 한국말을 손짓만 보고 이해해서 설명했다.", "한국말을", 1, false,
          R"({"word":"한국말","lang":"ko","phonetic":"hɑnɡuŋmɑl","lemma":"hangukmal","dict_def":"n. 韩语","context_meaning":"韩语","in_sentence":true,"sentence":"바둑언어는 통해서 한국인의 [[한국말]]을 손짓만 보고 이해해서 설명했다.","translation":"围棋语言相通，仅凭手势就能理解韩国人的[[韩语]]并作出解释。","highlight_in_translation":"韩语"})",
          "", R"({"a":[{"s":"한국인","t":"韩国人"},{"s":"한국말","t":"韩语"},{"s":"손짓","t":"手势"}]})", "한국말", "", "ko-KR", 60, 2 },
        { "이 영상은 진짜 볼 때마다 말이 안 돼.", "이 ", 0, false,
          R"({"word":"이","lang":"ko","phonetic":"i","lemma":"","dict_def":"det. 这个","context_meaning":"这个","in_sentence":true,"sentence":"[이] 영상은 진짜 볼 때마다 말이 안 돼.","translation":"[这个] 视频真的每次看都觉得不可思议。","highlight_in_translation":"这个"})",
          "", R"({"a":[{"s":"이","t":"这个"},{"s":"영상","t":"视频"}]})", "이", "", "ko-KR", 20, 2 },
        { "Japonca öğrenmeye çalışıyorum ve bu çocukların ayrı bir kelimesi var.", "öğrenmeye", 2, false,
          R"({"word":"öğrenmeye","lang":"tr","phonetic":"øːɾenmeˈje","lemma":"öğrenmek","dict_def":"v. 学习","context_meaning":"学习","in_sentence":true,"sentence":"Japonca [[öğrenmeye]] çalışıyorum ve bu çocukların ayrı bir kelimesi var.","translation":"我正在努力[[学习]]日语，而且孩子们有专门的词汇。","highlight_in_translation":"学习"})",
          "", R"({"a":[{"s":"Japonca","t":"日语"},{"s":"öğrenmeye","t":"学习"}]})", "öğrenmeye", "", "tr-TR", 90, 2 },
        { "Hablando del equipo de promoción de la película después del estreno.", "promoción", 4, false,
          R"({"word":"promoción","lang":"es","phonetic":"pɾomoˈθjon","lemma":"","dict_def":"n. 宣传","context_meaning":"宣传推广","in_sentence":true,"sentence":"Hablando del equipo de [[promoción]] de la película después del estreno.","translation":"正在谈论电影首映后的[[宣传]]团队。","highlight_in_translation":"宣传"})",
          "", R"({"a":[{"s":"equipo","t":"团队"},{"s":"promoción","t":"宣传"}]})", "promoción", "", "es-ES", 90, 2 },
        { "Mình tới thành phố Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn.", "thành phố năm", 1, false,
          R"({"word":"thành phố","lang":"vi","phonetic":"tʰaːɲ˨˩ fo˧˥","lemma":"","dict_def":"n. 城市","context_meaning":"城市","in_sentence":true,"sentence":"Mình tới [[thành phố]] Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn.","translation":"我来到了成都这座[[城市]]，简直像2050年的城市一样。","highlight_in_translation":"城市"})",
          "", R"({"a":[{"s":"Mình","t":"我"},{"s":"thành phố","t":"城市"},{"s":"Thành Đô","t":"成都"}]})", "thành phố", "", "vi-VN", 90, 2 },
        { "讲的不知所云，大家大喊 Juestic 并要求公平处理。", "Juestic", 2, false,
          R"({"context_meaning":"正义","typo_of":"Juestic","word":"justice","lang":"en","phonetic":"ˈdʒʌstɪs","lemma":"","dict_def":"n. 正义","in_sentence":true,"sentence":"讲的不知所云，大家大喊 [[Juestic]] 并要求公平处理。","translation":"","highlight_in_translation":""})",
          "", "{}", "justice", "Juestic", "en-US", 70, 0 },
    };

    for (const auto& j : journeys) {
        env.cfg.sourceLanguages = j.englishOnlyCfg ? std::vector<std::string>{ "en" } : std::vector<std::string>{ "en", "ja", "zh", "ko", "tr", "es", "vi" };
        layout.build(j.doc, j.hoverSub, j.hoverOff);
        server.clearHistory();
        std::atomic<int> mtCalls{ 0 };
        std::atomic<bool> sawVision{ false };
        server.setHandler([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.body.find("image_url") != std::string::npos) sawVision.store(true);
            if (req.body.find("\"S: ") != std::string::npos) return makeChatCompletionReply(j.alignJson);
            if (j.mtRecoveryReply[0] != '\0' && (req.body.find("Please accurately translate") != std::string::npos ||
                    req.body.find("Translate the following sentence 100%") != std::string::npos)) {
                mtCalls.fetch_add(1);
                return makeChatCompletionReply(j.mtRecoveryReply);
            }
            return makeChatCompletionReply(j.stage1Json);
        });

        if (env.popup.visible) { env.orch.onPopupDismissed(false); env.drainEvents(); }
        const uint64_t prevReq = env.popup.reqId;
        env.orch.beginPrefetchAt(layout.cursorX, layout.cursorY);
        env.orch.onHoldTriggeredAt(layout.cursorX, layout.cursorY);
        EXPECT_TRUE(env.waitUntil([&]() {
            return env.popup.reqId > prevReq && env.popup.visible && !env.popup.aiPending &&
                   env.popup.ai.ok && env.popup.ai.alignments.size() >= j.minAligns;
        }));

        const auto card = env.popup.buildCardModel();
        EXPECT_TRUE(!sawVision.load() && card.headword == j.expectHeadword && env.popup.dict.typoOriginal == j.expectTypoOrig);
        EXPECT_EQ(env.highlight.lastRect.width(), j.expectHighlightW);
        EXPECT_TRUE(env.popup.ai.sentence.text.find('[') == std::string::npos && env.popup.ai.translation.text.find('[') == std::string::npos);
        if (j.mtRecoveryReply[0] != '\0') EXPECT_TRUE(mtCalls.load() >= 1);
        if (std::string(j.expectHeadword) == "注射") EXPECT_TRUE(env.popup.dict.phonetic.empty());
        if (std::string(j.expectHeadword) == "한국말") EXPECT_TRUE(env.popup.dict.lemma.empty());
        if (!env.popup.ai.translation.text.empty()) {
            EXPECT_FALSE(translationHasUntranslatedSourceLeak(env.popup.ai.sentence.text, env.popup.ai.translation.text, env.cfg.targetLanguage));
        }
        env.popup.speakWord();
        EXPECT_EQ(resolveTtsLanguage(env.popup.lastSpokenText, env.popup.lastSpokenLangHint).bcp47, std::string(j.expectBcp47));
        EXPECT_TRUE(!env.history.empty() && env.history.items().front().query == j.expectHeadword);
        EXPECT_TRUE(server.requestCount() >= (j.minAligns > 0 ? 2u : 1u));
        const auto pl = computePopupPlacement(env.popup.anchorWordRect, env.capture.canvas.monitorRect,
            env.capture.canvas.workRect, false, 96, 396.0f, 96.0f, 440.0f, 220.0f);
        EXPECT_TRUE(pl.placedBelow ? (pl.cardTopPx >= env.popup.anchorWordRect.bottom) : (pl.anchorBottomPx <= env.popup.anchorWordRect.top));
    }

#ifdef _WIN32
    // Compact Windows OS integration: real Win32 UIA RichEdit/EDIT + real WinrtOcrEngine on ClearType bitmaps
    {
        platform::ScopedThreadInit comInit(true);
        static HMODULE sMsftEdit = LoadLibraryW(L"Msftedit.dll");
        const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        for (bool useRich : { true, false }) {
            const wchar_t* cls = (useRich && sMsftEdit) ? MSFTEDIT_CLASS : L"EDIT";
            HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls,
                L"Japonca \x00F6\x011Frenmeye \x00E7al\x0131\x015F\x0131yorum.",
                WS_POPUP | ES_MULTILINE | ES_LEFT | ES_READONLY,
                vx - 900, vy, 640, 140, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            EXPECT_TRUE(hwnd != nullptr);
            if (!hwnd) continue;
            HFONT hf = CreateFontW(-22, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(hf), TRUE);
            SetWindowPos(hwnd, HWND_BOTTOM, vx - 900, vy, 640, 140, SWP_SHOWWINDOW | SWP_NOACTIVATE);
            UpdateWindow(hwnd);
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            POINT pt{};
            if (std::wcscmp(cls, L"EDIT") != 0) {
                POINTL ptl{}; SendMessageW(hwnd, EM_POSFROMCHAR, reinterpret_cast<WPARAM>(&ptl), 9);
                pt = { ptl.x + 8, ptl.y + 10 };
            } else {
                const LRESULT r = SendMessageW(hwnd, EM_POSFROMCHAR, 9, 0);
                pt = { static_cast<short>(LOWORD(r)) + 8, static_cast<short>(HIWORD(r)) + 10 };
            }
            ClientToScreen(hwnd, &pt);
            OcrHit uiaHit = tryUiaWordPickupAtPoint(pt.x, pt.y, 96, nullptr, { { "en" } }, reinterpret_cast<uintptr_t>(hwnd));
            EXPECT_TRUE(uiaHit.found && uiaHit.fromDirectText && uiaHit.word == "öğrenmeye");
            DestroyWindow(hwnd);
            DeleteObject(hf);
        }

        WinrtOcrEngine realOcr;
        env.attachAll(&realOcr);
        struct WinBitmapCase { const wchar_t* font; std::vector<std::wstring> segs; size_t hoverIdx; const char* replyJson; const char* expectHeadword; };
        const WinBitmapCase bmpCases[] = {
            { L"Yu Gothic UI", { L"明らかに罠だとわかるので", L"警戒", L"されるようで" }, 1,
              R"({"word":"警戒","lang":"ja","phonetic":"けいかい","context_meaning":"警惕","in_sentence":true,"sentence":"明らかに罠だとわかるので[[警戒]]されるようで","translation":"明显是陷阱所以会引起[[警惕]]","highlight_in_translation":"警惕","alignments":[{"s":"警戒","t":"警惕"}]})", "警戒" },
            { L"Segoe UI", { L"Japonca ", L"öğrenmeye", L" çalışıyorum." }, 1,
              R"({"word":"öğrenmeye","lang":"tr","phonetic":"øːɾenmeˈje","context_meaning":"学习","in_sentence":true,"sentence":"Japonca [[öğrenmeye]] çalışıyorum.","translation":"我正在努力[[学习]]日语。","highlight_in_translation":"学习","alignments":[{"s":"öğrenmeye","t":"学习"}]})", "öğrenmeye" },
            { L"Segoe UI", { L"Hablando del equipo de ", L"promoción", L" de la película." }, 1,
              R"({"word":"promoción","lang":"es","phonetic":"pɾomoˈθjon","context_meaning":"宣传","in_sentence":true,"sentence":"Hablando del equipo de [[promoción]] de la película.","translation":"正在谈论电影的[[宣传]]团队。","highlight_in_translation":"宣传","alignments":[{"s":"promoción","t":"宣传"}]})", "promoción" },
            { L"Segoe UI", { L"Mình tới ", L"thành", L" phố Thành Đô." }, 1,
              R"({"word":"thành phố","lang":"vi","phonetic":"tʰaːɲ˨˩ fo˧˥","context_meaning":"城市","in_sentence":true,"sentence":"Mình tới [[thành phố]] Thành Đô.","translation":"我来到了成都这座[[城市]]。","highlight_in_translation":"城市","alignments":[{"s":"thành phố","t":"城市"}]})", "thành phố" },
        };
        for (const auto& bc : bmpCases) {
            CapturedImage img; std::vector<RectI> segs;
            EXPECT_TRUE(test_ocr::renderRealFontLineWin(bc.font, 24, 96, RGB(255, 255, 255), RGB(20, 24, 30), bc.segs, img, segs));
            img.monitorRect = { 0, 0, 2560, 1600 }; img.workRect = { 0, 0, 2560, 1560 }; img.targetRootHwnd = 0;
            env.capture.canvas = img;
            std::atomic<bool> sawImg{ false };
            server.setHandler([&](const RecordedHttpRequest& req) -> MockHttpReply {
                if (req.body.find("image_url") != std::string::npos) sawImg.store(true);
                return makeChatCompletionReply(bc.replyJson);
            });
            const int cx = (segs[bc.hoverIdx].left + segs[bc.hoverIdx].right) / 2;
            const int cy = (segs[bc.hoverIdx].top + segs[bc.hoverIdx].bottom) / 2;
            const uint64_t prevReq = env.popup.reqId;
            env.orch.onHoldTriggeredAt(cx, cy);
            EXPECT_TRUE(env.waitUntil([&]() { return env.popup.reqId > prevReq && env.popup.visible && !env.popup.aiPending && env.popup.ai.ok; }));
            EXPECT_TRUE(!env.popup.ocrHit.fromDirectText && env.popup.ocrHit.word != "H" && sawImg.load());
            EXPECT_EQ(env.popup.buildCardModel().headword, std::string(bc.expectHeadword));
        }
    }
#endif

    env.orch.stop();
    server.stop();
    env.dictMgr.loadFromPaths({});
    removeFileIfExistsW(dictPath);
}
