#include "dict/dict_manager.h"
#include "dict/hdict_reader.h"
#include "dict/lemmatizer.h"
#include "dict/mdx_reader.h"
#include "dict/phonetic_utils.h"
#include "dict/stardict_reader.h"
#include "common/log.h"
#include "common/utf8.h"

#include <algorithm>
#include <unordered_map>

namespace hoverdict {

namespace {

bool endsWithI(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() &&
           toLowerAscii(s.substr(s.size() - suf.size())) == toLowerAscii(suf);
}

bool isPureInflectionStub(const DictEntry& entry) {
    if (entry.senses.empty()) return true;
    if (entry.senses.size() != 1 || !entry.senses[0].pos.empty()) return false;
    const std::string& zh = entry.senses[0].zh;
    if (zh.empty() || zh.size() > 72) return false;
    static constexpr const char* kStubMarkers[] = {
        "的过去式", "的过去分词", "的现在分词", "的复数", "的第三人称", "的比较级", "的最高级"
    };
    for (const char* m : kStubMarkers) {
        if (zh.find(m) != std::string::npos) return true;
    }
    return false;
}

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
    auto tryLoad = [&](auto reader, const char* fmt, const std::string& p, const std::wstring& wp) {
        if (reader->open(wp)) next->push_back({ fmt, p, std::move(reader) });
        else logWarn(std::string("Could not open ") + fmt + ": " + p);
    };
    for (const auto& p : paths) {
        std::wstring wp = resolvePathW(p);
        if (endsWithI(p, ".hdict"))    tryLoad(std::make_unique<HdictReader>(), "HDICT", p, wp);
        else if (endsWithI(p, ".ifo")) tryLoad(std::make_unique<StarDictReader>(), "StarDict", p, wp);
        else if (endsWithI(p, ".mdx")) tryLoad(std::make_unique<MdxReader>(), "MDict", p, wp);
    }

    std::shared_ptr<const SlotList> old;
    {
        std::lock_guard<std::mutex> lock(mu_);
        old = std::move(dicts_);
        dicts_ = std::move(next);
    }
}

std::shared_ptr<const DictManager::SlotList> DictManager::snapshotSlots() const {
    std::lock_guard<std::mutex> lock(mu_);
    return dicts_;
}

bool DictManager::lookupExactAcrossDicts(const SlotList& slots, const std::string& lowerKey, DictEntry& out) const {
    for (size_t i = 0; i < slots.size(); ++i) {
        if (!slots[i].reader || !slots[i].reader->lookupExact(lowerKey, out)) continue;
        // If a higher-priority dictionary (e.g. FreeDict StarDict) has definitions but no phonetic,
        // borrow the phonetic from a lower-priority dictionary (e.g. ECDICT) for the same exact key.
        if (isMissingOrStubPhonetic(out.phonetic, out.headword)) {
            for (size_t j = i + 1; j < slots.size(); ++j) {
                if (!slots[j].reader) continue;
                DictEntry aux;
                if (slots[j].reader->lookupExact(lowerKey, aux) &&
                    !isMissingOrStubPhonetic(aux.phonetic, out.headword)) {
                    out.phonetic = std::move(aux.phonetic);
                    break;
                }
            }
        }
        return true;
    }
    return slots.empty() && lookupBuiltinFallback(lowerKey, out);
}

DictEntry DictManager::lookup(const std::string& rawWord) const {
    auto slots = snapshotSlots();
    DictEntry result;
    result.queriedWord = rawWord;

    auto candidates = generateLemmaCandidates(rawWord);
    std::string trimmed = trimAscii(rawWord);
    std::string lowUtf8 = toLowerUtf8(trimmed, false);
    if (!lowUtf8.empty() && !candidates.empty() && candidates[0] != lowUtf8) {
        candidates.insert(candidates.begin(), lowUtf8);
    }
    std::string lowTr = toLowerUtf8(trimmed, true);
    if (!lowTr.empty() && std::find(candidates.begin(), candidates.end(), lowTr) == candidates.end()) {
        candidates.push_back(std::move(lowTr));
    }
    if (candidates.empty()) return result;

    auto enrichWithLemma = [&](DictEntry& hit) {
        if (hit.lemma.empty()) return;
        std::string lowLem = toLowerAscii(hit.lemma);
        if (lowLem == toLowerAscii(hit.headword)) return;
        DictEntry baseHit;
        if (!lookupExactAcrossDicts(*slots, lowLem, baseHit)) return;
        if (hit.tags.empty() && !baseHit.tags.empty()) hit.tags = baseHit.tags;
        if (isPureInflectionStub(hit) && !baseHit.senses.empty()) {
            hit.senses = baseHit.senses;
            if (hit.enSenses.empty()) hit.enSenses = baseHit.enSenses;
            hit.lemma = baseHit.headword;
            if (hit.phonetic.empty()) hit.phonetic = baseHit.phonetic;
        }
    };

    auto tryCandidates = [&](const std::vector<std::string>& cands, const std::string& fallbackHw, DictEntry& hit) {
        for (size_t i = 0; i < cands.size(); ++i) {
            if (!lookupExactAcrossDicts(*slots, cands[i], hit)) continue;
            hit.queriedWord = rawWord;
            if (i == 0) enrichWithLemma(hit);
            else { hit.lemma = hit.headword; hit.headword = fallbackHw; }
            return true;
        }
        return false;
    };

    DictEntry hit;
    if (tryCandidates(candidates, rawWord, hit)) return hit;

    const std::string& exactLower = candidates[0];
    size_t dash = exactLower.find('-');
    if (dash != std::string::npos && dash > 1) {
        std::string noDash;
        for (char c : exactLower) if (c != '-') noDash.push_back(c);
        if (tryCandidates(generateLemmaCandidates(noDash), noDash, hit)) return hit;
    }

    return result;
}

std::vector<DictManager::LoadedDictInfo> DictManager::loadedInfo() const {
    auto slots = snapshotSlots();
    std::vector<LoadedDictInfo> out;
    out.reserve(slots->size());
    for (const auto& s : *slots) {
        out.push_back({ s.reader ? s.reader->name() : "", s.format,
                        s.reader ? s.reader->entryCount() : 0, s.path });
    }
    return out;
}

} // namespace hoverdict
