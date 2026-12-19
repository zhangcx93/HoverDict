#include "app/lookup_history.h"

#include "common/fs_utils.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <sstream>
#include <unordered_set>

namespace hoverdict {

namespace {

constexpr int kHistorySchemaVersion = 2;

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
    if (!ai.sourceLang.empty()) o["sourceLang"] = ai.sourceLang;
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
    ai.sourceLang = o.get("sourceLang").asString();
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

JsonValue serializeContextEntry(const LookupContextEntry& ctx) {
    JsonValue o = JsonValue::object();
    o["timestampMs"] = ctx.timestampMs;
    if (!ctx.sourceSentence.empty()) o["sourceSentence"] = ctx.sourceSentence;
    if (ctx.hasAi && ctx.ai.ok) o["ai"] = serializeAiResult(ctx.ai);
    return o;
}

LookupContextEntry deserializeContextEntry(const JsonValue& o) {
    LookupContextEntry ctx;
    if (!o.isObject()) return ctx;
    ctx.timestampMs = static_cast<int64_t>(o.get("timestampMs").asDouble(0.0));
    ctx.sourceSentence = o.get("sourceSentence").asString();
    if (o.has("ai") && o.get("ai").isObject()) {
        ctx.ai = deserializeAiResult(o.get("ai"));
        ctx.hasAi = ctx.ai.ok;
    }
    return ctx;
}

std::string collapseWhitespaceSingleLine(const std::string& s, size_t maxBytes) {
    std::string out = collapseSpacesUtf8(s, true, maxBytes + 8);
    if (out.size() > maxBytes) {
        out = trimAscii(truncateUtf8Bytes(out, maxBytes)) + "\xE2\x80\xA6";
    }
    return out;
}

std::unordered_set<std::string> extractSentenceShingles(const std::string& raw) {
    std::unordered_set<std::string> out;
    if (raw.empty()) return out;
    const bool trMode = hasTurkishSpecificChars(raw);
    std::string low = toLowerUtf8(raw, trMode);

    std::string curAlpha;
    std::vector<std::string> curCjk;

    auto flushAlpha = [&]() {
        if (!curAlpha.empty()) {
            out.insert(curAlpha);
            curAlpha.clear();
        }
    };
    auto flushCjk = [&]() {
        if (curCjk.size() == 1) {
            out.insert(curCjk[0]);
        } else if (curCjk.size() >= 2) {
            for (size_t i = 0; i + 1 < curCjk.size(); ++i) {
                out.insert(curCjk[i] + curCjk[i + 1]);
            }
        }
        curCjk.clear();
    };

    for (size_t pos = 0; pos < low.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(low, pos);
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) {
            flushAlpha();
            curCjk.push_back(low.substr(b0, pos - b0));
        } else if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) {
            flushCjk();
            curAlpha.append(low, b0, pos - b0);
        } else {
            flushAlpha();
            flushCjk();
        }
    }
    flushAlpha();
    flushCjk();
    return out;
}

std::string extractCoreMeaning(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    int parenDepth = 0;
    for (size_t pos = 0; pos < raw.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(raw, pos);
        if (cp == '(' || cp == 0xFF08u) {
            ++parenDepth;
            continue;
        }
        if (cp == ')' || cp == 0xFF09u) {
            if (parenDepth > 0) --parenDepth;
            continue;
        }
        if (parenDepth == 0) out.append(raw, b0, pos - b0);
    }
    return trimAscii(out);
}

std::string normalizeMeaningClause(const std::string& raw) {
    const bool trMode = hasTurkishSpecificChars(raw);
    std::string low = toLowerUtf8(collapseSpacesUtf8(raw, true, 128), trMode);
    // Strip trailing Chinese adjectival/adverbial particles ("的", "地") so "位阻的" matches "位阻".
    while (low.size() >= 3) {
        const std::string tail = low.substr(low.size() - 3);
        if (tail == "\xE7\x9A\x84" || tail == "\xE5\x9C\xB0") {
            low.resize(low.size() - 3);
        } else {
            break;
        }
    }
    return trimAscii(low);
}

std::vector<std::string> splitMeaningClauses(const std::string& core) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        std::string norm = normalizeMeaningClause(cur);
        if (!norm.empty()) out.push_back(std::move(norm));
        cur.clear();
    };
    for (size_t pos = 0; pos < core.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(core, pos);
        if (cp == ';' || cp == ',' || cp == '/' || cp == '|' ||
            cp == 0xFF1B /*；*/ || cp == 0xFF0C /*，*/ || cp == 0x3001 /*、*/ || cp == 0xFF5C /*｜*/) {
            flush();
        } else {
            cur.append(core, b0, pos - b0);
        }
    }
    flush();
    return out;
}

std::unordered_set<uint32_t> extractCjkCodepoints(const std::string& s) {
    std::unordered_set<uint32_t> out;
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) {
            if (cp != 0x7684u && cp != 0x5730u) out.insert(cp); // ignore structural particle 的/地
        }
    }
    return out;
}

bool contextsMatch(const LookupContextEntry& a, const LookupContextEntry& b) {
    const std::string aEff = a.effectiveSentence();
    const std::string bEff = b.effectiveSentence();
    const std::string aMeaning = (a.hasAi && a.ai.ok) ? trimAscii(a.ai.contextMeaning) : std::string{};
    const std::string bMeaning = (b.hasAi && b.ai.ok) ? trimAscii(b.ai.contextMeaning) : std::string{};

    if (!aEff.empty() && !bEff.empty()) {
        if (LookupHistoryStore::areSentencesSimilar(aEff, bEff)) return true;
        if (!a.sourceSentence.empty() && !b.sourceSentence.empty() &&
            LookupHistoryStore::areSentencesSimilar(a.sourceSentence, b.sourceSentence)) {
            return true;
        }
        if (!a.sourceSentence.empty() && LookupHistoryStore::areSentencesSimilar(a.sourceSentence, bEff)) {
            return true;
        }
        if (!b.sourceSentence.empty() && LookupHistoryStore::areSentencesSimilar(aEff, b.sourceSentence)) {
            return true;
        }
        return false;
    }

    if (aEff.empty() && bEff.empty()) {
        if (aMeaning.empty() || bMeaning.empty()) return true;
        return LookupHistoryStore::areMeaningsSimilar(aMeaning, bMeaning);
    }

    // One encounter has a sentence and the other has none (e.g., standalone pick vs prose pick):
    // merge whenever the sentence-less encounter expresses the same meaning (or adds no meaning).
    const std::string& noSentMeaning = aEff.empty() ? aMeaning : bMeaning;
    const std::string& withSentMeaning = aEff.empty() ? bMeaning : aMeaning;
    if (noSentMeaning.empty()) return true;
    if (withSentMeaning.empty()) return false;
    return LookupHistoryStore::areMeaningsSimilar(withSentMeaning, noSentMeaning);
}

void mergeIntoExistingContext(LookupContextEntry& dst, LookupContextEntry& src) {
    const bool srcNewer = src.timestampMs >= dst.timestampMs;
    const bool dstHasSent = !dst.effectiveSentence().empty();
    const bool srcHasSent = !src.effectiveSentence().empty();
    dst.timestampMs = std::max(dst.timestampMs, src.timestampMs);

    if (dstHasSent && !srcHasSent) {
        // Never discard a real captured sentence when absorbing a redundant sentence-less encounter.
        if ((!dst.hasAi || !dst.ai.ok) && src.hasAi && src.ai.ok) {
            dst.hasAi = true;
            dst.ai = std::move(src.ai);
        }
        return;
    }
    if (!dstHasSent && srcHasSent) {
        if (!src.sourceSentence.empty()) dst.sourceSentence = std::move(src.sourceSentence);
        if (src.hasAi && src.ai.ok) {
            dst.hasAi = true;
            dst.ai = std::move(src.ai);
        }
        return;
    }

    if (!src.sourceSentence.empty() && (dst.sourceSentence.empty() || srcNewer)) {
        dst.sourceSentence = std::move(src.sourceSentence);
    }
    if (src.hasAi && src.ai.ok && (!dst.hasAi || !dst.ai.ok || srcNewer)) {
        dst.hasAi = true;
        dst.ai = std::move(src.ai);
    }
}

} // namespace

std::string LookupHistoryStore::defaultFilePathUtf8() {
    std::string dir = platform::getUserDataDirUtf8();
    if (dir.empty()) dir = getExeDirUtf8();
    if (!dir.empty() && dir.back() != '/' && dir.back() != '\\') dir.push_back('/');
    return dir + "history.json";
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

bool LookupHistoryStore::areSentencesSimilar(const std::string& a, const std::string& b) {
    const auto setA = extractSentenceShingles(a);
    const auto setB = extractSentenceShingles(b);
    if (setA.empty() && setB.empty()) return true;
    if (setA.empty() || setB.empty()) return false;

    const auto& smaller = (setA.size() <= setB.size()) ? setA : setB;
    const auto& larger = (setA.size() <= setB.size()) ? setB : setA;
    size_t inter = 0;
    for (const auto& tok : smaller) {
        if (larger.find(tok) != larger.end()) ++inter;
    }
    const size_t minSz = smaller.size();
    const size_t unionSz = setA.size() + setB.size() - inter;
    return (inter * 100 >= minSz * 55) || (inter * 100 >= unionSz * 45);
}

bool LookupHistoryStore::areMeaningsSimilar(const std::string& a, const std::string& b) {
    const std::string ta = trimAscii(a);
    const std::string tb = trimAscii(b);
    if (ta.empty() && tb.empty()) return true;
    if (ta.empty() || tb.empty()) return false;

    const std::string coreA = extractCoreMeaning(ta);
    const std::string coreB = extractCoreMeaning(tb);
    const std::string& effA = coreA.empty() ? ta : coreA;
    const std::string& effB = coreB.empty() ? tb : coreB;

    const auto clausesA = splitMeaningClauses(effA);
    const auto clausesB = splitMeaningClauses(effB);
    for (const auto& ca : clausesA) {
        const size_t cpA = countUtf8Codepoints(ca);
        for (const auto& cb : clausesB) {
            if (ca == cb) return true;
            const size_t cpB = countUtf8Codepoints(cb);
            if (cpA >= 2 && cpB >= 2) {
                if ((ca.size() < cb.size() && cb.find(ca) != std::string::npos) ||
                    (cb.size() < ca.size() && ca.find(cb) != std::string::npos)) {
                    return true;
                }
            }
        }
    }

    const auto shA = extractSentenceShingles(effA);
    const auto shB = extractSentenceShingles(effB);
    if (!shA.empty() && !shB.empty()) {
        const auto& sm = (shA.size() <= shB.size()) ? shA : shB;
        const auto& lg = (shA.size() <= shB.size()) ? shB : shA;
        size_t inter = 0;
        for (const auto& tok : sm) if (lg.find(tok) != lg.end()) ++inter;
        if (inter * 100 >= sm.size() * 45) return true;
    }

    const auto cjkA = extractCjkCodepoints(effA);
    const auto cjkB = extractCjkCodepoints(effB);
    if (cjkA.size() >= 2 && cjkB.size() >= 2) {
        const auto& sm = (cjkA.size() <= cjkB.size()) ? cjkA : cjkB;
        const auto& lg = (cjkA.size() <= cjkB.size()) ? cjkB : cjkA;
        size_t inter = 0;
        for (uint32_t cp : sm) if (lg.find(cp) != lg.end()) ++inter;
        if (inter * 100 >= sm.size() * 55) return true;
    }

    return areSentencesSimilar(ta, tb);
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

AiExplainResult LookupHistoryStore::sanitizeAiForHistory(const AiExplainResult& ai) {
    AiExplainResult out = ai;
    out.typoOf.clear();
    return out;
}

void LookupHistoryStore::syncLatestContextFields(LookupHistoryItem& item) {
    if (!item.contexts.empty()) {
        const auto& top = item.contexts.front();
        item.sourceSentence = top.sourceSentence;
        item.hasAi = top.hasAi && top.ai.ok;
        item.ai = item.hasAi ? top.ai : AiExplainResult{};
    } else {
        item.sourceSentence.clear();
        item.hasAi = false;
        item.ai = AiExplainResult{};
    }
}

void LookupHistoryStore::mergeContextEntry(LookupHistoryItem& item, LookupContextEntry incoming) {
    incoming.ai.typoOf.clear();
    if (!incoming.hasContent()) {
        syncLatestContextFields(item);
        return;
    }

    int matchIdx = -1;
    for (size_t i = 0; i < item.contexts.size(); ++i) {
        if (contextsMatch(item.contexts[i], incoming)) {
            matchIdx = static_cast<int>(i);
            break;
        }
    }

    if (matchIdx >= 0) {
        mergeIntoExistingContext(item.contexts[static_cast<size_t>(matchIdx)], incoming);
    } else {
        item.contexts.push_back(std::move(incoming));
    }

    // Sort newest-first so latest sentence/meaning is always on top
    std::stable_sort(item.contexts.begin(), item.contexts.end(),
                     [](const LookupContextEntry& a, const LookupContextEntry& b) {
                         return a.timestampMs > b.timestampMs;
                     });

    // Collapse any newly-overlapping contexts (e.g. after AI cleaned a raw OCR excerpt)
    for (size_t i = 0; i < item.contexts.size(); ++i) {
        for (size_t j = i + 1; j < item.contexts.size(); ) {
            if (contextsMatch(item.contexts[i], item.contexts[j])) {
                mergeIntoExistingContext(item.contexts[i], item.contexts[j]);
                item.contexts.erase(item.contexts.begin() + static_cast<std::ptrdiff_t>(j));
            } else {
                ++j;
            }
        }
    }

    if (item.contexts.size() > kMaxContextsPerItem) {
        item.contexts.resize(kMaxContextsPerItem);
    }
    syncLatestContextFields(item);
}

int LookupHistoryStore::findIndexByQuery(const std::string& query, uint64_t excludeId) const {
    const std::string qKey = normalizeTextKey(query, 160);
    if (qKey.empty()) return -1;
    for (size_t i = 0; i < items_.size(); ++i) {
        const auto& it = items_[i];
        if (excludeId != 0 && it.id == excludeId) continue;
        if (normalizeTextKey(it.query, 160) == qKey) return static_cast<int>(i);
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
    for (auto it = hoverReqToBinding_.begin(); it != hoverReqToBinding_.end(); ) {
        if (findIndexById(it->second.itemId) < 0) it = hoverReqToBinding_.erase(it);
        else ++it;
    }
    if (hoverReqToBinding_.size() > 64) hoverReqToBinding_.clear();

    for (auto it = manualReqToBinding_.begin(); it != manualReqToBinding_.end(); ) {
        if (findIndexById(it->second.itemId) < 0) it = manualReqToBinding_.erase(it);
        else ++it;
    }
    if (manualReqToBinding_.size() > 64) manualReqToBinding_.clear();
}

uint64_t LookupHistoryStore::upsertHistoryItem(const std::string& query,
                                               bool isSentence,
                                               LookupOrigin origin,
                                               int64_t ts,
                                               const std::string& targetLang,
                                               LookupContextEntry* ctx,
                                               bool& outCreated) {
    int dupIdx = findIndexByQuery(query);
    if (dupIdx >= 0) {
        auto& existing = items_[static_cast<size_t>(dupIdx)];
        existing.query = query;
        existing.isSentence = isSentence;
        if (origin == LookupOrigin::HoverPick) existing.origin = origin;
        existing.timestampMs = std::max(existing.timestampMs, ts);
        existing.lookupCount = std::max(1, existing.lookupCount) + 1;
        if (!targetLang.empty()) existing.targetLanguage = targetLang;
        if (ctx && ctx->hasContent()) mergeContextEntry(existing, std::move(*ctx));
        uint64_t id = existing.id;
        moveToFront(static_cast<size_t>(dupIdx));
        outCreated = false;
        return id;
    }

    LookupHistoryItem item;
    item.id = nextId_++;
    item.query = query;
    item.isSentence = isSentence;
    item.origin = origin;
    item.timestampMs = ts;
    item.lookupCount = 1;
    item.targetLanguage = targetLang;
    if (ctx && ctx->hasContent()) mergeContextEntry(item, std::move(*ctx));
    uint64_t id = item.id;
    items_.insert(items_.begin(), std::move(item));
    trimToCapacity();
    outCreated = true;
    return id;
}

uint64_t LookupHistoryStore::recordHoverOffline(uint64_t reqId,
                                                const OcrHit& hit,
                                                const DictEntry& entry,
                                                const std::string& targetLang,
                                                int64_t timestampMs) {
    std::string q = trimAscii(!hit.word.empty() ? hit.word : entry.headword);
    if (q.empty()) return 0;

    const int64_t ts = (timestampMs > 0) ? timestampMs : nowEpochMs();
    const std::string sent = hit.hasSentenceContext ? trimAscii(hit.sentence) : std::string{};
    LookupContextEntry ctx{ ts, sent, false, {} };
    bool created = false;
    uint64_t id = upsertHistoryItem(q, false, LookupOrigin::HoverPick, ts, targetLang,
                                    sent.empty() ? nullptr : &ctx, created);
    if (reqId != 0) hoverReqToBinding_[reqId] = { id, created, ts, sent };
    return id;
}

uint64_t LookupHistoryStore::updateHoverAi(uint64_t reqId,
                                           const AiExplainResult& ai,
                                           const DictEntry* correctedDict,
                                           const std::string& targetLang,
                                           int64_t timestampMs) {
    if (!ai.ok) return 0;

    HoverReqBinding binding{};
    int idx = -1;
    if (reqId != 0) {
        auto it = hoverReqToBinding_.find(reqId);
        if (it != hoverReqToBinding_.end()) {
            binding = it->second;
            idx = findIndexById(binding.itemId);
        }
    }

    const int64_t ts = (timestampMs > 0) ? timestampMs
                                         : (binding.timestampMs > 0 ? binding.timestampMs : nowEpochMs());
    AiExplainResult cleanAi = sanitizeAiForHistory(ai);
    std::string finalWord;
    if (correctedDict && !correctedDict->headword.empty()) {
        finalWord = trimAscii(!cleanAi.word.empty() ? cleanAi.word : correctedDict->headword);
    } else if (!cleanAi.word.empty()) {
        finalWord = trimAscii(cleanAi.word);
    }

    if (idx >= 0) {
        auto& boundItem = items_[static_cast<size_t>(idx)];
        const bool wordChanged = !finalWord.empty() &&
                                 normalizeTextKey(finalWord) != normalizeTextKey(boundItem.query);

        LookupContextEntry ctx;
        ctx.timestampMs = (binding.timestampMs > 0) ? binding.timestampMs : ts;
        ctx.sourceSentence = !cleanAi.sentence.text.empty() ? cleanAi.sentence.text : binding.rawSentence;
        ctx.hasAi = true;
        ctx.ai = std::move(cleanAi);

        if (!wordChanged) {
            if (!finalWord.empty()) boundItem.query = finalWord;
            if (!targetLang.empty()) boundItem.targetLanguage = targetLang;
            boundItem.timestampMs = std::max(boundItem.timestampMs, ctx.timestampMs);
            mergeContextEntry(boundItem, std::move(ctx));
            return boundItem.id;
        }

        // AI corrected the picked word (e.g. spelling typo fix "Juestic"->"justice" or OCR fix):
        // Never leave the temporary misspelled/misread entry behind in history!
        if (binding.createdNewItem) {
            items_.erase(items_.begin() + idx);
        } else {
            boundItem.lookupCount = std::max(1, boundItem.lookupCount - 1);
            if (!binding.rawSentence.empty()) {
                for (size_t ci = 0; ci < boundItem.contexts.size(); ++ci) {
                    if (!boundItem.contexts[ci].hasAi &&
                        boundItem.contexts[ci].timestampMs == binding.timestampMs &&
                        boundItem.contexts[ci].sourceSentence == binding.rawSentence) {
                        boundItem.contexts.erase(boundItem.contexts.begin() + static_cast<std::ptrdiff_t>(ci));
                        break;
                    }
                }
                syncLatestContextFields(boundItem);
            }
        }

        const int64_t ctxTs = ctx.timestampMs;
        bool created = false;
        uint64_t tid = upsertHistoryItem(finalWord, false, LookupOrigin::HoverPick, ctxTs, targetLang, &ctx, created);
        if (reqId != 0) hoverReqToBinding_[reqId] = { tid, created, ctxTs, binding.rawSentence };
        pruneReqBindings();
        return tid;
    }

    // Vision fallback path (no prior offline hit)
    if (finalWord.empty()) return 0;
    const std::string rawSent = trimAscii(cleanAi.sentence.text);
    LookupContextEntry ctx{ ts, rawSent, true, std::move(cleanAi) };
    bool created = false;
    uint64_t id = upsertHistoryItem(finalWord, false, LookupOrigin::HoverPick, ts, targetLang, &ctx, created);
    if (reqId != 0) hoverReqToBinding_[reqId] = { id, created, ts, rawSent };
    return id;
}

uint64_t LookupHistoryStore::updateHoverAlignments(uint64_t reqId,
                                                   const std::vector<WordAlignment>& alignments) {
    if (reqId == 0 || alignments.empty()) return 0;
    auto it = hoverReqToBinding_.find(reqId);
    if (it == hoverReqToBinding_.end()) return 0;
    int idx = findIndexById(it->second.itemId);
    if (idx < 0) return 0;
    auto& item = items_[static_cast<size_t>(idx)];
    bool updated = false;
    for (auto& ctx : item.contexts) {
        if (ctx.hasAi && ctx.ai.ok &&
            (it->second.timestampMs <= 0 || ctx.timestampMs == it->second.timestampMs)) {
            ctx.ai.alignments = alignments;
            updated = true;
            break;
        }
    }
    if (!updated && !item.contexts.empty() && item.contexts.front().hasAi && item.contexts.front().ai.ok) {
        item.contexts.front().ai.alignments = alignments;
        updated = true;
    }
    if (!updated) return 0;
    syncLatestContextFields(item);
    return item.id;
}

uint64_t LookupHistoryStore::recordManualSearch(uint64_t reqId,
                                                const std::string& query,
                                                bool isSentence,
                                                const DictEntry* /*entry*/,
                                                const std::string& targetLang,
                                                int64_t timestampMs) {
    std::string q = trimAscii(query);
    if (q.empty()) return 0;

    const int64_t ts = (timestampMs > 0) ? timestampMs : nowEpochMs();
    bool created = false;
    uint64_t id = upsertHistoryItem(q, isSentence, LookupOrigin::ManualSearch, ts, targetLang, nullptr, created);
    if (reqId != 0) manualReqToBinding_[reqId] = { id, created, ts };
    return id;
}

void LookupHistoryStore::bindManualAiRequestToItem(uint64_t reqId, uint64_t itemId) {
    if (reqId != 0 && itemId != 0) {
        int idx = findIndexById(itemId);
        if (idx >= 0) {
            manualReqToBinding_[reqId] = { itemId, false, items_[static_cast<size_t>(idx)].timestampMs };
        }
    }
}

uint64_t LookupHistoryStore::updateManualAi(uint64_t reqId,
                                            const AiExplainResult& ai,
                                            const DictEntry* updatedDict,
                                            const std::string& targetLang) {
    if (!ai.ok || reqId == 0) return 0;
    auto it = manualReqToBinding_.find(reqId);
    if (it == manualReqToBinding_.end()) return 0;
    ManualReqBinding binding = it->second;
    int idx = findIndexById(binding.itemId);
    if (idx < 0) return 0;

    auto& boundItem = items_[static_cast<size_t>(idx)];
    AiExplainResult cleanAi = sanitizeAiForHistory(ai);
    const int64_t ts = (binding.timestampMs > 0) ? binding.timestampMs
                                                 : (boundItem.timestampMs > 0 ? boundItem.timestampMs : nowEpochMs());

    std::string finalWord;
    if (!boundItem.isSentence) {
        if (updatedDict && !updatedDict->headword.empty()) {
            finalWord = trimAscii(updatedDict->headword);
        } else if (!cleanAi.word.empty()) {
            finalWord = trimAscii(cleanAi.word);
        }
    }

    LookupContextEntry ctx;
    ctx.timestampMs = ts;
    ctx.sourceSentence = cleanAi.sentence.text;
    ctx.hasAi = true;
    ctx.ai = std::move(cleanAi);

    const bool wordChanged = !boundItem.isSentence && !finalWord.empty() &&
                             normalizeTextKey(finalWord) != normalizeTextKey(boundItem.query);
    if (!wordChanged) {
        if (!finalWord.empty()) boundItem.query = finalWord;
        if (!targetLang.empty()) boundItem.targetLanguage = targetLang;
        mergeContextEntry(boundItem, std::move(ctx));
        return boundItem.id;
    }

    // Spelling typo correction in Main UI (e.g. "homeostacis" -> "homeostasis"):
    // remove temporary misspelled item and store/merge ONLY the corrected word.
    if (binding.createdNewItem) {
        items_.erase(items_.begin() + idx);
    } else {
        boundItem.lookupCount = std::max(1, boundItem.lookupCount - 1);
    }

    bool created = false;
    uint64_t tid = upsertHistoryItem(finalWord, false, LookupOrigin::ManualSearch, ts, targetLang, &ctx, created);
    manualReqToBinding_[reqId] = { tid, created, ts };
    pruneReqBindings();
    return tid;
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
    hoverReqToBinding_.clear();
    manualReqToBinding_.clear();
}

const LookupHistoryItem* LookupHistoryStore::findById(uint64_t id) const {
    int idx = findIndexById(id);
    return (idx >= 0) ? &items_[static_cast<size_t>(idx)] : nullptr;
}

JsonValue LookupHistoryStore::serializeItemsToJson(const std::vector<LookupHistoryItem>& items) {
    JsonValue root = JsonValue::object();
    root["version"] = kHistorySchemaVersion;
    JsonValue arr = JsonValue::array();
    for (const auto& item : items) {
        JsonValue o = JsonValue::object();
        o["id"] = static_cast<int64_t>(item.id);
        o["query"] = item.query;
        o["isSentence"] = item.isSentence;
        o["origin"] = (item.origin == LookupOrigin::ManualSearch) ? "manual" : "hover";
        o["timestampMs"] = item.timestampMs;
        o["lookupCount"] = std::max(1, item.lookupCount);
        if (!item.targetLanguage.empty()) o["targetLanguage"] = item.targetLanguage;
        if (!item.contexts.empty()) {
            JsonValue ctxArr = JsonValue::array();
            for (const auto& c : item.contexts) {
                if (c.hasContent()) ctxArr.push_back(serializeContextEntry(c));
            }
            if (!ctxArr.asArray().empty()) o["contexts"] = std::move(ctxArr);
        } else {
            if (!item.sourceSentence.empty()) o["sourceSentence"] = item.sourceSentence;
            if (item.hasAi && item.ai.ok) o["ai"] = serializeAiResult(item.ai);
        }
        arr.push_back(std::move(o));
    }
    root["items"] = std::move(arr);
    return root;
}

JsonValue LookupHistoryStore::serializeToJson() const {
    return serializeItemsToJson(items_);
}

bool LookupHistoryStore::deserializeFromJson(const JsonValue& root) {
    if (!root.isObject()) return false;
    const auto& arr = root.get("items");
    if (!arr.isArray()) return false;

    const int schemaVer = root.get("version").asInt(1);
    items_.clear();
    hoverReqToBinding_.clear();
    manualReqToBinding_.clear();
    uint64_t maxSeenId = 0;
    std::unordered_map<std::string, size_t> seenByKey;
    seenByKey.reserve(arr.asArray().size());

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
        item.lookupCount = std::max(1, v.get("lookupCount").asInt(1));
        item.targetLanguage = v.get("targetLanguage").asString();

        if (v.has("contexts") && v.get("contexts").isArray()) {
            const auto& ctxJson = v.get("contexts").asArray();
            if (schemaVer >= 2) {
                item.contexts.reserve(std::min<size_t>(ctxJson.size(), kMaxContextsPerItem));
                for (const auto& cv : ctxJson) {
                    LookupContextEntry ce = deserializeContextEntry(cv);
                    if (ce.timestampMs <= 0) ce.timestampMs = item.timestampMs;
                    if (ce.hasContent()) {
                        item.contexts.push_back(std::move(ce));
                        if (item.contexts.size() >= kMaxContextsPerItem) break;
                    }
                }
                syncLatestContextFields(item);
            } else {
                for (const auto& cv : ctxJson) {
                    LookupContextEntry ce = deserializeContextEntry(cv);
                    if (ce.timestampMs <= 0) ce.timestampMs = item.timestampMs;
                    if (ce.hasContent()) mergeContextEntry(item, std::move(ce));
                }
            }
        } else {
            // Backwards compatibility with schema v1 single-context items
            LookupContextEntry legacy;
            legacy.timestampMs = item.timestampMs;
            legacy.sourceSentence = v.get("sourceSentence").asString();
            if (v.has("ai") && v.get("ai").isObject()) {
                legacy.ai = deserializeAiResult(v.get("ai"));
                legacy.hasAi = legacy.ai.ok;
            }
            if (legacy.hasContent()) mergeContextEntry(item, std::move(legacy));
        }

        const std::string qKey = normalizeTextKey(item.query, 160);
        auto dupIt = qKey.empty() ? seenByKey.end() : seenByKey.find(qKey);
        if (dupIt != seenByKey.end()) {
            auto& existing = items_[dupIt->second];
            const bool incomingNewer = item.timestampMs > existing.timestampMs;
            existing.lookupCount += item.lookupCount;
            if (incomingNewer) {
                existing.query = item.query;
                existing.timestampMs = item.timestampMs;
                existing.origin = item.origin;
                if (!item.targetLanguage.empty()) existing.targetLanguage = item.targetLanguage;
            }
            for (auto& ce : item.contexts) {
                mergeContextEntry(existing, std::move(ce));
            }
        } else {
            if (!qKey.empty()) seenByKey.emplace(qKey, items_.size());
            items_.push_back(std::move(item));
            if (items_.size() >= maxItems_) break;
        }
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
    return writeJsonFileUtf8(pathUtf8, snapshot, 2);
}

bool LookupHistoryStore::saveToFile(const std::string& pathUtf8) const {
    return saveJsonSnapshotAtomic(pathUtf8, serializeToJson());
}

} // namespace hoverdict
