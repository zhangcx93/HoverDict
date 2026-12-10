#include "app/lookup_history.h"

#include "common/fs_utils.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <sstream>

namespace hoverdict {

namespace {

constexpr int kHistorySchemaVersion = 1;

JsonValue serializeSpans(const std::vector<TextSpan>& spans) {
    JsonValue arr = JsonValue::array();
    for (const auto& sp : spans) {
        JsonValue o = JsonValue::object();
        o["s"] = static_cast<int64_t>(sp.start);
        o["l"] = static_cast<int64_t>(sp.length);
        arr.push_back(std::move(o));
    }
    return arr;
}

std::vector<TextSpan> deserializeSpans(const JsonValue& arr) {
    std::vector<TextSpan> out;
    if (!arr.isArray()) return out;
    out.reserve(arr.asArray().size());
    for (const auto& v : arr.asArray()) {
        if (!v.isObject()) continue;
        int s = v.get("s").asInt(-1);
        int l = v.get("l").asInt(0);
        if (s >= 0 && l > 0) {
            out.push_back({ static_cast<size_t>(s), static_cast<size_t>(l) });
        }
    }
    return out;
}

JsonValue serializeHighlightedText(const HighlightedText& ht) {
    JsonValue o = JsonValue::object();
    o["text"] = ht.text;
    if (!ht.highlights.empty()) {
        o["highlights"] = serializeSpans(ht.highlights);
    }
    return o;
}

HighlightedText deserializeHighlightedText(const JsonValue& o) {
    HighlightedText ht;
    if (!o.isObject()) return ht;
    ht.text = o.get("text").asString();
    if (o.has("highlights")) {
        ht.highlights = deserializeSpans(o.get("highlights"));
    }
    return ht;
}

JsonValue serializeAiResult(const AiExplainResult& ai) {
    JsonValue o = JsonValue::object();
    o["ok"] = ai.ok;
    if (!ai.word.empty()) o["word"] = ai.word;
    if (!ai.phonetic.empty()) o["phonetic"] = ai.phonetic;
    if (!ai.lemma.empty()) o["lemma"] = ai.lemma;
    if (!ai.dictDef.empty()) o["dictDef"] = ai.dictDef;
    if (!ai.contextMeaning.empty()) o["contextMeaning"] = ai.contextMeaning;
    if (!ai.providerLabel.empty()) o["providerLabel"] = ai.providerLabel;
    if (ai.elapsedMs > 0.0) o["elapsedMs"] = ai.elapsedMs;
    if (!ai.sentence.text.empty()) o["sentence"] = serializeHighlightedText(ai.sentence);
    if (!ai.translation.text.empty()) o["translation"] = serializeHighlightedText(ai.translation);
    if (!ai.alignments.empty()) {
        JsonValue arr = JsonValue::array();
        for (const auto& al : ai.alignments) {
            if (al.sourceSpans.empty() || al.translationSpans.empty()) continue;
            JsonValue ao = JsonValue::object();
            ao["src"] = serializeSpans(al.sourceSpans);
            ao["tr"] = serializeSpans(al.translationSpans);
            arr.push_back(std::move(ao));
        }
        if (!arr.asArray().empty()) o["alignments"] = std::move(arr);
    }
    return o;
}

AiExplainResult deserializeAiResult(const JsonValue& o) {
    AiExplainResult ai;
    if (!o.isObject()) return ai;
    ai.ok = o.get("ok").asBool(false);
    ai.word = o.get("word").asString();
    ai.phonetic = o.get("phonetic").asString();
    ai.lemma = o.get("lemma").asString();
    ai.dictDef = o.get("dictDef").asString();
    ai.contextMeaning = o.get("contextMeaning").asString();
    ai.providerLabel = o.get("providerLabel").asString();
    ai.elapsedMs = o.get("elapsedMs").asDouble(0.0);
    if (o.has("sentence")) ai.sentence = deserializeHighlightedText(o.get("sentence"));
    if (o.has("translation")) ai.translation = deserializeHighlightedText(o.get("translation"));
    if (o.has("alignments") && o.get("alignments").isArray()) {
        for (const auto& av : o.get("alignments").asArray()) {
            if (!av.isObject()) continue;
            WordAlignment wa;
            wa.sourceSpans = deserializeSpans(av.get("src"));
            wa.translationSpans = deserializeSpans(av.get("tr"));
            if (!wa.sourceSpans.empty() && !wa.translationSpans.empty()) {
                ai.alignments.push_back(std::move(wa));
            }
        }
    }
    return ai;
}

std::string collapseWhitespaceSingleLine(const std::string& s, size_t maxBytes) {
    std::string out;
    out.reserve(std::min(s.size(), maxBytes + 8));
    bool prevSpace = true;
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prevSpace) {
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            prevSpace = false;
        }
        if (out.size() >= maxBytes + 8) break;
    }
    out = trimAscii(out);
    if (out.size() > maxBytes) {
        out = truncateUtf8Bytes(out, maxBytes);
        out = trimAscii(out);
        out += "\xE2\x80\xA6";
    }
    return out;
}

} // namespace

std::string LookupHistoryStore::defaultFilePathUtf8() {
    std::string dir = platform::getUserDataDirUtf8();
    if (dir.empty()) dir = getExeDirUtf8();
    if (!dir.empty() && dir.back() != '/' && dir.back() != '\\') dir.push_back('/');
    return dir + "history.json";
}

std::string LookupHistoryStore::cleanSourceAppName(const std::string& processName) {
    std::string s = trimAscii(processName);
    if (s.empty()) return {};
    size_t slash = s.find_last_of("/\\");
    if (slash != std::string::npos) s = s.substr(slash + 1);
    if (s.size() > 4 && asciiCaseInsensitiveEquals(s.substr(s.size() - 4), ".exe")) {
        s.resize(s.size() - 4);
    }
    if (s.size() > 4 && asciiCaseInsensitiveEquals(s.substr(s.size() - 4), ".app")) {
        s.resize(s.size() - 4);
    }
    return trimAscii(s);
}

std::string LookupHistoryStore::buildSummaryPreview(const DictEntry* entry,
                                                    const AiExplainResult* ai,
                                                    const std::string& targetLang) {
    if (ai && ai->ok) {
        if (!ai->contextMeaning.empty()) {
            return collapseWhitespaceSingleLine(ai->contextMeaning, 120);
        }
        if (!ai->translation.text.empty()) {
            return collapseWhitespaceSingleLine(ai->translation.text, 120);
        }
    }
    if (entry) {
        const bool preferZh = isChineseTargetLanguage(targetLang);
        auto pickFromSenses = [&](const std::vector<DictSense>& senses) -> std::string {
            for (const auto& s : senses) {
                std::string txt = preferZh ? (!s.zh.empty() ? s.zh : s.en)
                                           : (!s.en.empty() ? s.en : s.zh);
                if (!txt.empty()) {
                    std::string prefix = s.pos.empty() ? "" : (s.pos + " ");
                    return collapseWhitespaceSingleLine(prefix + txt, 120);
                }
            }
            return {};
        };
        if (!entry->dictBlocks.empty()) {
            for (const auto& blk : entry->dictBlocks) {
                const auto& senses = (!preferZh && !blk.enSenses.empty()) ? blk.enSenses : blk.senses;
                std::string s = pickFromSenses(senses);
                if (!s.empty()) return s;
                if (!blk.fullSections.empty()) {
                    for (const auto& sec : blk.fullSections) {
                        if (!sec.lines.empty()) {
                            std::string prefix = sec.heading.empty() ? "" : (sec.heading + " ");
                            return collapseWhitespaceSingleLine(prefix + sec.lines[0], 120);
                        }
                    }
                }
                if (!blk.rawFallback.empty()) {
                    return collapseWhitespaceSingleLine(blk.rawFallback, 120);
                }
            }
        }
        const auto& senses = (!preferZh && !entry->enSenses.empty()) ? entry->enSenses : entry->senses;
        if (std::string s = pickFromSenses(senses); !s.empty()) return s;
        if (!entry->rawFallback.empty()) {
            return collapseWhitespaceSingleLine(entry->rawFallback, 120);
        }
    }
    return {};
}

std::string LookupHistoryStore::formatRelativeTime(int64_t timestampMs, int64_t nowMs, UiLang uiLang) {
    if (timestampMs <= 0) return {};
    int64_t diffSec = (nowMs > timestampMs) ? ((nowMs - timestampMs) / 1000) : 0;
    if (diffSec < 60) {
        return std::string(trUtf8(uiLang, StrId::MainTimeJustNow));
    }
    if (diffSec < 3600) {
        return trFmtUtf8(uiLang, StrId::MainTimeMinsFmt, std::to_string(diffSec / 60));
    }
    if (diffSec < 86400) {
        return trFmtUtf8(uiLang, StrId::MainTimeHoursFmt, std::to_string(diffSec / 3600));
    }
    return trFmtUtf8(uiLang, StrId::MainTimeDaysFmt, std::to_string(diffSec / 86400));
}

std::string LookupHistoryStore::formatPickLocation(const LookupHistoryItem& item) {
    std::string app = cleanSourceAppName(item.sourceApp);
    std::string title = collapseWhitespaceSingleLine(item.sourceWindowTitle, 72);
    if (app.empty()) return title;
    if (title.empty() || toLowerUtf8(title, false) == toLowerUtf8(app, false)) return app;
    return app + " \xC2\xB7 " + title;
}

int64_t LookupHistoryStore::nowEpochMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string LookupHistoryStore::formatPlainTextForCopy(const std::string& query,
                                                       bool isSentence,
                                                       const DictEntry& dict,
                                                       const AiExplainResult* ai,
                                                       const std::string& targetLang) {
    if (isSentence) {
        if (ai && ai->ok) {
            if (!ai->translation.text.empty()) return ai->translation.text;
            if (!ai->contextMeaning.empty()) return ai->contextMeaning;
        }
        return query;
    }

    std::ostringstream ss;
    const std::string hw = !dict.headword.empty() ? dict.headword : query;
    ss << hw;
    std::string ph = formatPhoneticForDisplay(hw, dict.phonetic);
    if (!ph.empty()) ss << "  " << ph;

    const bool preferZh = isChineseTargetLanguage(targetLang);
    bool wroteSenses = false;
    auto writeSenses = [&](const std::vector<DictSense>& senses) {
        size_t count = 0;
        for (const auto& s : senses) {
            std::string txt = preferZh ? (!s.zh.empty() ? s.zh : s.en)
                                       : (!s.en.empty() ? s.en : s.zh);
            if (txt.empty()) continue;
            ss << "\n";
            if (!s.pos.empty()) ss << s.pos << " ";
            ss << txt;
            wroteSenses = true;
            if (++count >= 6) break;
        }
    };
    const auto& primarySenses = (!preferZh && !dict.enSenses.empty()) ? dict.enSenses : dict.senses;
    writeSenses(primarySenses);
    if (!wroteSenses && !dict.rawFallback.empty()) {
        ss << "\n" << dict.rawFallback;
    }

    if (ai && ai->ok) {
        if (!ai->contextMeaning.empty()) ss << "\n\n" << ai->contextMeaning;
        if (!ai->sentence.text.empty()) ss << "\n" << ai->sentence.text;
        if (!ai->translation.text.empty()) ss << "\n" << ai->translation.text;
    }
    return ss.str();
}

std::string LookupHistoryStore::normalizeTextKey(const std::string& s, size_t maxBytes) {
    std::string collapsed = collapseWhitespaceSingleLine(s, maxBytes);
    const bool trMode = hasTurkishSpecificChars(collapsed);
    return toLowerUtf8(collapsed, trMode);
}

std::string LookupHistoryStore::computeContextSignature(LookupOrigin origin,
                                                        const std::string& sourceSentence,
                                                        const std::string& aiSentence,
                                                        const std::string& sourceApp,
                                                        const std::string& sourceWindowTitle) {
    if (origin == LookupOrigin::ManualSearch) return "manual";
    if (!sourceSentence.empty()) return "s:" + normalizeTextKey(sourceSentence, 140);
    if (!aiSentence.empty()) return "s:" + normalizeTextKey(aiSentence, 140);
    std::string app = normalizeTextKey(cleanSourceAppName(sourceApp), 48);
    std::string win = normalizeTextKey(sourceWindowTitle, 80);
    return "w:" + app + "|" + win;
}

int LookupHistoryStore::findDuplicateIndex(LookupOrigin origin,
                                           const std::string& query,
                                           const std::string& contextSig,
                                           uint64_t excludeId) const {
    const std::string qKey = normalizeTextKey(query, 160);
    if (qKey.empty()) return -1;
    for (size_t i = 0; i < items_.size(); ++i) {
        const auto& it = items_[i];
        if (excludeId != 0 && it.id == excludeId) continue;
        if (it.origin != origin) continue;
        if (normalizeTextKey(it.query, 160) != qKey) continue;
        std::string itSig = computeContextSignature(it.origin, it.sourceSentence,
                                                    it.hasAi ? it.ai.sentence.text : std::string{},
                                                    it.sourceApp, it.sourceWindowTitle);
        if (itSig == contextSig) return static_cast<int>(i);
    }
    return -1;
}

int LookupHistoryStore::findIndexById(uint64_t id) const {
    if (id == 0) return -1;
    for (size_t i = 0; i < items_.size(); ++i) {
        if (items_[i].id == id) return static_cast<int>(i);
    }
    return -1;
}

void LookupHistoryStore::moveToFront(size_t idx) {
    if (idx == 0 || idx >= items_.size()) return;
    LookupHistoryItem moved = std::move(items_[idx]);
    items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(idx));
    items_.insert(items_.begin(), std::move(moved));
}

void LookupHistoryStore::trimToCapacity() {
    if (items_.size() > maxItems_) {
        items_.resize(maxItems_);
        pruneReqBindings();
    }
}

void LookupHistoryStore::pruneReqBindings() {
    auto pruneMap = [&](std::unordered_map<uint64_t, uint64_t>& mp) {
        for (auto it = mp.begin(); it != mp.end(); ) {
            if (findIndexById(it->second) < 0) it = mp.erase(it);
            else ++it;
        }
        if (mp.size() > 64) {
            mp.clear();
        }
    };
    pruneMap(hoverReqToItemId_);
    pruneMap(manualReqToItemId_);
}

uint64_t LookupHistoryStore::recordHoverOffline(uint64_t reqId,
                                                const OcrHit& hit,
                                                const DictEntry& entry,
                                                const ScreenContext& screenCtx,
                                                const std::string& targetLang,
                                                int64_t timestampMs) {
    std::string q = trimAscii(!hit.word.empty() ? hit.word : entry.headword);
    if (q.empty()) return 0;

    const int64_t ts = (timestampMs > 0) ? timestampMs : nowEpochMs();
    const std::string app = cleanSourceAppName(screenCtx.processName);
    const std::string win = trimAscii(screenCtx.windowTitle);
    const std::string sent = hit.hasSentenceContext ? trimAscii(hit.sentence) : std::string{};
    const std::string sig = computeContextSignature(LookupOrigin::HoverPick, sent, {}, app, win);

    int dupIdx = findDuplicateIndex(LookupOrigin::HoverPick, q, sig);
    if (dupIdx >= 0) {
        auto& existing = items_[static_cast<size_t>(dupIdx)];
        existing.query = q;
        existing.timestampMs = ts;
        if (!app.empty()) existing.sourceApp = app;
        if (!win.empty()) existing.sourceWindowTitle = win;
        if (!sent.empty()) existing.sourceSentence = sent;
        if (!targetLang.empty()) existing.targetLanguage = targetLang;
        std::string preview = buildSummaryPreview(&entry, existing.hasAi ? &existing.ai : nullptr, targetLang);
        if (!preview.empty()) existing.summaryPreview = std::move(preview);
        uint64_t id = existing.id;
        moveToFront(static_cast<size_t>(dupIdx));
        if (reqId != 0) hoverReqToItemId_[reqId] = id;
        return id;
    }

    LookupHistoryItem item;
    item.id = nextId_++;
    item.query = q;
    item.isSentence = false;
    item.origin = LookupOrigin::HoverPick;
    item.timestampMs = ts;
    item.sourceApp = app;
    item.sourceWindowTitle = win;
    item.sourceSentence = sent;
    item.targetLanguage = targetLang;
    item.summaryPreview = buildSummaryPreview(&entry, nullptr, targetLang);
    uint64_t id = item.id;
    items_.insert(items_.begin(), std::move(item));
    trimToCapacity();
    if (reqId != 0) hoverReqToItemId_[reqId] = id;
    return id;
}

uint64_t LookupHistoryStore::updateHoverAi(uint64_t reqId,
                                           const AiExplainResult& ai,
                                           const DictEntry* correctedDict,
                                           const ScreenContext& fallbackScreenCtx,
                                           const std::string& targetLang,
                                           int64_t timestampMs) {
    if (!ai.ok) return 0;

    int idx = -1;
    if (reqId != 0) {
        auto it = hoverReqToItemId_.find(reqId);
        if (it != hoverReqToItemId_.end()) {
            idx = findIndexById(it->second);
        }
    }

    const int64_t ts = (timestampMs > 0) ? timestampMs : nowEpochMs();

    if (idx >= 0) {
        auto& item = items_[static_cast<size_t>(idx)];
        if (correctedDict && !correctedDict->headword.empty()) {
            std::string cw = trimAscii(!ai.word.empty() ? ai.word : correctedDict->headword);
            if (!cw.empty()) item.query = cw;
        } else if (!ai.word.empty()) {
            item.query = trimAscii(ai.word);
        }
        if (item.sourceSentence.empty() && !ai.sentence.text.empty()) {
            item.sourceSentence = ai.sentence.text;
        }
        item.hasAi = true;
        item.ai = ai;
        if (!targetLang.empty()) item.targetLanguage = targetLang;
        std::string preview = buildSummaryPreview(correctedDict, &ai, targetLang);
        if (!preview.empty()) item.summaryPreview = std::move(preview);

        // If AI corrected word/sentence to match an older duplicate entry, remove the older duplicate.
        const std::string sig = computeContextSignature(item.origin, item.sourceSentence,
                                                        item.ai.sentence.text,
                                                        item.sourceApp, item.sourceWindowTitle);
        uint64_t id = item.id;
        int dupIdx = findDuplicateIndex(item.origin, item.query, sig, id);
        if (dupIdx >= 0) {
            items_.erase(items_.begin() + dupIdx);
            pruneReqBindings();
        }
        return id;
    }

    // Vision fallback path (no prior offline hit)
    std::string word = trimAscii(!ai.word.empty() ? ai.word : (correctedDict ? correctedDict->headword : std::string{}));
    if (word.empty()) return 0;

    const std::string app = cleanSourceAppName(fallbackScreenCtx.processName);
    const std::string win = trimAscii(fallbackScreenCtx.windowTitle);
    const std::string sent = trimAscii(ai.sentence.text);
    const std::string sig = computeContextSignature(LookupOrigin::HoverPick, sent, sent, app, win);

    int dupIdx = findDuplicateIndex(LookupOrigin::HoverPick, word, sig);
    if (dupIdx >= 0) {
        auto& existing = items_[static_cast<size_t>(dupIdx)];
        existing.query = word;
        existing.timestampMs = ts;
        if (!app.empty()) existing.sourceApp = app;
        if (!win.empty()) existing.sourceWindowTitle = win;
        if (!sent.empty()) existing.sourceSentence = sent;
        existing.hasAi = true;
        existing.ai = ai;
        if (!targetLang.empty()) existing.targetLanguage = targetLang;
        std::string preview = buildSummaryPreview(correctedDict, &ai, targetLang);
        if (!preview.empty()) existing.summaryPreview = std::move(preview);
        uint64_t id = existing.id;
        moveToFront(static_cast<size_t>(dupIdx));
        if (reqId != 0) hoverReqToItemId_[reqId] = id;
        return id;
    }

    LookupHistoryItem item;
    item.id = nextId_++;
    item.query = word;
    item.isSentence = false;
    item.origin = LookupOrigin::HoverPick;
    item.timestampMs = ts;
    item.sourceApp = app;
    item.sourceWindowTitle = win;
    item.sourceSentence = sent;
    item.targetLanguage = targetLang;
    item.hasAi = true;
    item.ai = ai;
    item.summaryPreview = buildSummaryPreview(correctedDict, &ai, targetLang);
    uint64_t id = item.id;
    items_.insert(items_.begin(), std::move(item));
    trimToCapacity();
    if (reqId != 0) hoverReqToItemId_[reqId] = id;
    return id;
}

uint64_t LookupHistoryStore::updateHoverAlignments(uint64_t reqId,
                                                   const std::vector<WordAlignment>& alignments) {
    if (reqId == 0 || alignments.empty()) return 0;
    auto it = hoverReqToItemId_.find(reqId);
    if (it == hoverReqToItemId_.end()) return 0;
    int idx = findIndexById(it->second);
    if (idx < 0) return 0;
    auto& item = items_[static_cast<size_t>(idx)];
    if (!item.hasAi) return 0;
    item.ai.alignments = alignments;
    return item.id;
}

uint64_t LookupHistoryStore::recordManualSearch(uint64_t reqId,
                                                const std::string& query,
                                                bool isSentence,
                                                const DictEntry* entry,
                                                const std::string& targetLang,
                                                int64_t timestampMs) {
    std::string q = trimAscii(query);
    if (q.empty()) return 0;

    const int64_t ts = (timestampMs > 0) ? timestampMs : nowEpochMs();
    const std::string sig = computeContextSignature(LookupOrigin::ManualSearch, {}, {}, {}, {});
    int dupIdx = findDuplicateIndex(LookupOrigin::ManualSearch, q, sig);
    if (dupIdx >= 0) {
        auto& existing = items_[static_cast<size_t>(dupIdx)];
        existing.query = q;
        existing.isSentence = isSentence;
        existing.timestampMs = ts;
        if (!targetLang.empty()) existing.targetLanguage = targetLang;
        std::string preview = buildSummaryPreview(entry, existing.hasAi ? &existing.ai : nullptr, targetLang);
        if (!preview.empty()) existing.summaryPreview = std::move(preview);
        uint64_t id = existing.id;
        moveToFront(static_cast<size_t>(dupIdx));
        if (reqId != 0) manualReqToItemId_[reqId] = id;
        return id;
    }

    LookupHistoryItem item;
    item.id = nextId_++;
    item.query = q;
    item.isSentence = isSentence;
    item.origin = LookupOrigin::ManualSearch;
    item.timestampMs = ts;
    item.targetLanguage = targetLang;
    item.summaryPreview = buildSummaryPreview(entry, nullptr, targetLang);
    uint64_t id = item.id;
    items_.insert(items_.begin(), std::move(item));
    trimToCapacity();
    if (reqId != 0) manualReqToItemId_[reqId] = id;
    return id;
}

void LookupHistoryStore::bindManualAiRequestToItem(uint64_t reqId, uint64_t itemId) {
    if (reqId != 0 && itemId != 0 && findIndexById(itemId) >= 0) {
        manualReqToItemId_[reqId] = itemId;
    }
}

uint64_t LookupHistoryStore::updateManualAi(uint64_t reqId,
                                            const AiExplainResult& ai,
                                            const DictEntry* updatedDict,
                                            const std::string& targetLang) {
    if (!ai.ok || reqId == 0) return 0;
    auto it = manualReqToItemId_.find(reqId);
    if (it == manualReqToItemId_.end()) return 0;
    int idx = findIndexById(it->second);
    if (idx < 0) return 0;

    auto& item = items_[static_cast<size_t>(idx)];
    item.hasAi = true;
    item.ai = ai;
    if (!targetLang.empty()) item.targetLanguage = targetLang;
    std::string preview = buildSummaryPreview(updatedDict, &ai, targetLang);
    if (!preview.empty()) item.summaryPreview = std::move(preview);
    return item.id;
}

bool LookupHistoryStore::removeById(uint64_t id) {
    int idx = findIndexById(id);
    if (idx < 0) return false;
    items_.erase(items_.begin() + idx);
    pruneReqBindings();
    return true;
}

void LookupHistoryStore::clear() {
    items_.clear();
    hoverReqToItemId_.clear();
    manualReqToItemId_.clear();
}

const LookupHistoryItem* LookupHistoryStore::findById(uint64_t id) const {
    int idx = findIndexById(id);
    return (idx >= 0) ? &items_[static_cast<size_t>(idx)] : nullptr;
}

JsonValue LookupHistoryStore::serializeToJson() const {
    JsonValue root = JsonValue::object();
    root["version"] = kHistorySchemaVersion;
    JsonValue arr = JsonValue::array();
    for (const auto& item : items_) {
        JsonValue o = JsonValue::object();
        o["id"] = static_cast<int64_t>(item.id);
        o["query"] = item.query;
        o["isSentence"] = item.isSentence;
        o["origin"] = (item.origin == LookupOrigin::ManualSearch) ? "manual" : "hover";
        o["timestampMs"] = item.timestampMs;
        if (!item.sourceApp.empty()) o["sourceApp"] = item.sourceApp;
        if (!item.sourceWindowTitle.empty()) o["sourceWindowTitle"] = item.sourceWindowTitle;
        if (!item.sourceSentence.empty()) o["sourceSentence"] = item.sourceSentence;
        if (!item.summaryPreview.empty()) o["summaryPreview"] = item.summaryPreview;
        if (!item.targetLanguage.empty()) o["targetLanguage"] = item.targetLanguage;
        if (item.hasAi && item.ai.ok) {
            o["ai"] = serializeAiResult(item.ai);
        }
        arr.push_back(std::move(o));
    }
    root["items"] = std::move(arr);
    return root;
}

bool LookupHistoryStore::deserializeFromJson(const JsonValue& root) {
    if (!root.isObject()) return false;
    const auto& arr = root.get("items");
    if (!arr.isArray()) return false;

    items_.clear();
    hoverReqToItemId_.clear();
    manualReqToItemId_.clear();
    uint64_t maxSeenId = 0;

    for (const auto& v : arr.asArray()) {
        if (!v.isObject()) continue;
        std::string q = trimAscii(v.get("query").asString());
        if (q.empty()) continue;

        LookupHistoryItem item;
        double idRaw = v.get("id").asDouble(0.0);
        item.id = (idRaw >= 1.0) ? static_cast<uint64_t>(idRaw) : (maxSeenId + 1);
        maxSeenId = std::max(maxSeenId, item.id);
        item.query = std::move(q);
        item.isSentence = v.get("isSentence").asBool(false);
        item.origin = (v.get("origin").asString() == "manual")
            ? LookupOrigin::ManualSearch : LookupOrigin::HoverPick;
        item.timestampMs = static_cast<int64_t>(v.get("timestampMs").asDouble(0.0));
        item.sourceApp = v.get("sourceApp").asString();
        item.sourceWindowTitle = v.get("sourceWindowTitle").asString();
        item.sourceSentence = v.get("sourceSentence").asString();
        item.summaryPreview = v.get("summaryPreview").asString();
        item.targetLanguage = v.get("targetLanguage").asString();

        if (v.has("ai") && v.get("ai").isObject()) {
            item.ai = deserializeAiResult(v.get("ai"));
            item.hasAi = item.ai.ok;
        }
        items_.push_back(std::move(item));
        if (items_.size() >= maxItems_) break;
    }

    nextId_ = std::max<uint64_t>(nextId_, maxSeenId + 1);
    return true;
}

bool LookupHistoryStore::loadFromFile(const std::string& pathUtf8) {
    if (pathUtf8.empty() || !fileExistsUtf8(pathUtf8)) return false;
    JsonValue root;
    if (!readJsonFileUtf8(pathUtf8, root)) return false;
    return deserializeFromJson(root);
}

bool LookupHistoryStore::saveJsonSnapshotAtomic(const std::string& pathUtf8, const JsonValue& snapshot) {
    if (pathUtf8.empty()) return false;
    auto dst = fsPathFromUtf8(pathUtf8);
    if (dst.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(dst.parent_path(), ec);
    }
    const std::string tmpPath = pathUtf8 + ".tmp";
    if (!writeJsonFileUtf8(tmpPath, snapshot, 2)) {
        removeFileIfExistsUtf8(tmpPath);
        return false;
    }
    if (!atomicReplaceFileW(utf8ToWide(tmpPath), utf8ToWide(pathUtf8))) {
        removeFileIfExistsUtf8(tmpPath);
        return false;
    }
    return true;
}

bool LookupHistoryStore::saveToFile(const std::string& pathUtf8) const {
    return saveJsonSnapshotAtomic(pathUtf8, serializeToJson());
}

} // namespace hoverdict
