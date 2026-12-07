#include "dict/dict_manager.h"
#include "dict/lemmatizer.h"
#include "common/log.h"
#include "common/utf8.h"

#include <algorithm>
#include <unordered_map>

namespace hoverdict {

namespace {

bool endsWithI(const std::string& s, const std::string& suf) {
    if (s.size() < suf.size()) return false;
    return toLowerAscii(s.substr(s.size() - suf.size())) == toLowerAscii(suf);
}

// Detects pure morphological cross-reference stubs in ECDICT such as "go的过去式" or "run的过去式"
// that have no POS and no actual lexical gloss, so we can enrich them with the base lemma's senses.
bool isPureInflectionStub(const DictEntry& entry) {
    if (entry.senses.empty()) return true;
    if (entry.senses.size() != 1 || !entry.senses[0].pos.empty()) return false;
    const std::string& zh = entry.senses[0].zh;
    if (zh.empty() || zh.size() > 72) return false;
    static const char* kStubMarkers[] = {
        "\xE7\x9A\x84\xE8\xBF\x87\xE5\x8E\xBB\xE5\xBC\x8F",             // 的过去式
        "\xE7\x9A\x84\xE8\xBF\x87\xE5\x8E\xBB\xE5\x88\x86\xE8\xAF\x8D", // 的过去分词
        "\xE7\x9A\x84\xE7\x8E\xB0\xE5\x9C\xA8\xE5\x88\x86\xE8\xAF\x8D", // 的现在分词
        "\xE7\x9A\x84\xE5\xA4\x8D\xE6\x95\xB0",                         // 的复数
        "\xE7\x9A\x84\xE7\xAC\xAC\xE4\xB8\x89\xE4\xBA\xBA\xE7\xA7\xB0", // 的第三人称
        "\xE7\x9A\x84\xE6\xAF\x94\xE8\xBE\x83\xE7\xBA\xA7",             // 的比较级
        "\xE7\x9A\x84\xE6\x9C\x80\xE9\xAB\x98\xE7\xBA\xA7"              // 的最高级
    };
    for (const char* m : kStubMarkers) {
        if (zh.find(m) != std::string::npos) return true;
    }
    return false;
}

// Built-in minimal emergency fallback dictionary if user hasn't generated ecdict.hdict yet
bool lookupBuiltinFallback(const std::string& lowerKey, DictEntry& out) {
    struct MiniItem { const char* phonetic; const char* zh; const char* tags; };
    static const std::unordered_map<std::string, MiniItem> kMini = {
        {"hover", {"ˈhʌvə", "v. 盘旋；悬停；徘徊\nn. 悬停；徘徊", "CET6"}},
        {"dictionary", {"ˈdɪkʃənəri", "n. 词典；字典", "CET4"}},
        {"ephemeral", {"ɪˈfemərəl", "adj. 短暂的；转瞬即逝的", "GRE"}},
        {"ubiquitous", {"juːˈbɪkwɪtəs", "adj. 无处不在的；普遍存在的", "GRE"}},
        {"serendipity", {"ˌserənˈdɪpəti", "n. 意外发现珍奇事物的运气；机缘巧合", "GRE"}},
        {"resilient", {"rɪˈzɪliənt", "adj. 有弹性的；能迅速恢复的；有韧性的", "TOEFL"}},
        {"pragmatic", {"præɡˈmætɪk", "adj. 务实的；实用主义的", "GRE"}},
        {"latency", {"ˈleɪtənsi", "n. 延迟；潜伏期", "CS"}},
        {"render", {"ˈrendə", "v. 渲染；使成为；提供；表现", "CET6"}},
        {"window", {"ˈwɪndəʊ", "n. 窗户；窗口", "CET4"}},
        {"translate", {"trænsˈleɪt", "v. 翻译；转化；解释", "CET4"}},
        {"sentence", {"ˈsentəns", "n. 句子；判决\nv. 宣判", "CET4"}},
        {"context", {"ˈkɒntekst", "n. 上下文；语境；背景", "CET4"}}
    };
    auto it = kMini.find(lowerKey);
    if (it == kMini.end()) return false;
    out = DictEntry{};
    out.found = true;
    out.headword = lowerKey;
    out.phonetic = it->second.phonetic;
    out.tags = it->second.tags;
    out.source = "Built-in Mini";
    out.senses = parseEcdictSenses(it->second.zh, "");
    return true;
}

} // namespace

void DictManager::loadFromPaths(const std::vector<std::string>& paths) {
    auto next = std::make_shared<SlotList>();
    for (const auto& p : paths) {
        std::wstring wp = resolvePathW(p);
        if (endsWithI(p, ".hdict")) {
            auto r = std::make_unique<HdictReader>();
            if (r->open(wp)) {
                DictSlot s;
                s.format = "HDICT";
                s.path = p;
                s.hdict = std::move(r);
                next->push_back(std::move(s));
            } else {
                logWarn("Could not open HDICT: " + p);
            }
        } else if (endsWithI(p, ".ifo")) {
            auto r = std::make_unique<StarDictReader>();
            if (r->open(wp)) {
                DictSlot s;
                s.format = "StarDict";
                s.path = p;
                s.stardict = std::move(r);
                next->push_back(std::move(s));
            } else {
                logWarn("Could not open StarDict: " + p);
            }
        } else if (endsWithI(p, ".mdx")) {
            auto r = std::make_unique<MdxReader>();
            if (r->open(wp)) {
                DictSlot s;
                s.format = "MDict";
                s.path = p;
                s.mdx = std::move(r);
                next->push_back(std::move(s));
            } else {
                logWarn("Could not open MDX: " + p);
            }
        }
    }

    std::shared_ptr<const SlotList> old;
    {
        std::lock_guard<std::mutex> lock(mu_);
        old = std::move(dicts_);
        dicts_ = std::move(next);
    }
    // `old` is destroyed outside the lock so concurrent readers never block!
}

std::shared_ptr<const DictManager::SlotList> DictManager::snapshotSlots() const {
    std::lock_guard<std::mutex> lock(mu_);
    return dicts_;
}

bool DictManager::lookupExactAcrossDicts(const SlotList& slots, const std::string& lowerKey, DictEntry& out) const {
    for (const auto& slot : slots) {
        if (slot.hdict && slot.hdict->lookupExact(lowerKey, out)) return true;
        if (slot.stardict && slot.stardict->lookupExact(lowerKey, out)) return true;
        if (slot.mdx && slot.mdx->lookupExact(lowerKey, out)) return true;
    }
    if (slots.empty()) {
        return lookupBuiltinFallback(lowerKey, out);
    }
    return false;
}

DictEntry DictManager::lookup(const std::string& rawWord) const {
    auto slots = snapshotSlots();
    DictEntry result;
    result.queriedWord = rawWord;

    auto candidates = generateLemmaCandidates(rawWord);
    // Also add proper UTF-8 lowercased & Turkish lowercased forms for non-ASCII words
    // (e.g. "İstanbul" -> "istanbul", "Güneş" -> "güneş", "Işık" -> "ışık", Chinese words as-is).
    auto appendUnique = [&](const std::string& cand) {
        if (cand.empty()) return;
        if (std::find(candidates.begin(), candidates.end(), cand) == candidates.end()) {
            candidates.push_back(cand);
        }
    };
    std::string trimmed = trimAscii(rawWord);
    std::string lowUtf8 = toLowerUtf8(trimmed, false);
    if (!lowUtf8.empty() && !candidates.empty() && candidates[0] != lowUtf8) {
        // Prioritize true Unicode lowercase at front for exact non-ASCII lookups
        candidates.insert(candidates.begin(), lowUtf8);
    }
    std::string lowTr = toLowerUtf8(trimmed, true);
    appendUnique(lowTr);
    if (candidates.empty()) return result;

    const std::string& exactLower = candidates[0];

    auto enrichWithLemma = [&](DictEntry& hit) {
        if (hit.lemma.empty()) return;
        std::string lowLem = toLowerAscii(hit.lemma);
        if (lowLem == toLowerAscii(hit.headword)) return;
        DictEntry baseHit;
        if (!lookupExactAcrossDicts(*slots, lowLem, baseHit)) return;
        if (hit.tags.empty() && !baseHit.tags.empty()) {
            hit.tags = baseHit.tags;
        }
        if (isPureInflectionStub(hit) && !baseHit.senses.empty()) {
            hit.senses = baseHit.senses;
            if (hit.enSenses.empty()) hit.enSenses = baseHit.enSenses;
            hit.lemma = baseHit.headword;
            if (hit.phonetic.empty()) hit.phonetic = baseHit.phonetic;
        }
    };

    for (size_t i = 0; i < candidates.size(); ++i) {
        DictEntry hit;
        if (lookupExactAcrossDicts(*slots, candidates[i], hit)) {
            hit.queriedWord = rawWord;
            if (i == 0) {
                enrichWithLemma(hit);
            } else {
                hit.lemma = hit.headword;
                hit.headword = rawWord;
            }
            return hit;
        }
    }

    // Hyphenated fallback (e.g. "well-known" or "repre-sentations" -> try collapsed word + lemmas)
    size_t dash = exactLower.find('-');
    if (dash != std::string::npos && dash > 1) {
        std::string noDash;
        for (char c : exactLower) if (c != '-') noDash.push_back(c);
        auto noDashCands = generateLemmaCandidates(noDash);
        for (size_t i = 0; i < noDashCands.size(); ++i) {
            DictEntry hit;
            if (lookupExactAcrossDicts(*slots, noDashCands[i], hit)) {
                hit.queriedWord = rawWord;
                if (i == 0) {
                    enrichWithLemma(hit);
                } else {
                    hit.lemma = hit.headword;
                    hit.headword = noDash;
                }
                return hit;
            }
        }
    }

    return result;
}

std::vector<DictManager::LoadedDictInfo> DictManager::loadedInfo() const {
    auto slots = snapshotSlots();
    std::vector<LoadedDictInfo> out;
    for (const auto& s : *slots) {
        LoadedDictInfo info;
        info.format = s.format;
        info.path = s.path;
        if (s.hdict) { info.name = s.hdict->name(); info.entries = s.hdict->entryCount(); }
        else if (s.stardict) { info.name = s.stardict->name(); info.entries = s.stardict->entryCount(); }
        else if (s.mdx) { info.name = s.mdx->name(); info.entries = s.mdx->entryCount(); }
        out.push_back(std::move(info));
    }
    return out;
}

} // namespace hoverdict
