#include "dict/dict_manager.h"
#include "dict/dict_downloader.h"
#include "dict/hdict_reader.h"
#include "dict/lemmatizer.h"
#include "dict/mdx_reader.h"
#include "dict/phonetic_utils.h"
#include "dict/stardict_reader.h"
#include "dict/system_dict.h"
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

void DictManager::loadFromPaths(const std::vector<std::string>& paths,
                                bool includeSystemDict,
                                const std::string& accent,
                                bool firstMatchOnly) {
    firstMatchOnly_.store(firstMatchOnly, std::memory_order_release);
    auto next = std::make_shared<SlotList>();
    auto inferHeadwordLang = [](const IDictReader& r, const std::string& rawPath) -> std::string {
        // 1. Check explicit FreeDict pair naming (e.g. "freedict-fra-eng" -> "fr", "freedict-deu-tur" -> "de")
        std::string lowP = toLowerAscii(rawPath);
        std::replace(lowP.begin(), lowP.end(), '\\', '/');
        size_t fdPos = lowP.rfind("freedict-");
        if (fdPos != std::string::npos) {
            size_t s0 = fdPos + 9;
            size_t dash = lowP.find('-', s0);
            if (dash != std::string::npos && (dash - s0) >= 2 && (dash - s0) <= 3) {
                std::string code = iso639_3ToShortCode(lowP.substr(s0, dash - s0));
                if (code.size() == 2) return code;
            }
        }
        // 2. Closed-class vocabulary probes across scripts and major Latin languages
        const bool hasZh = r.containsExact("\xE7\x9A\x84") && r.containsExact("\xE4\xB8\xAD\xE5\x9B\xBD");
        const bool hasJa = r.containsExact("\xE3\x81\x99\xE3\x82\x8B") && r.containsExact("\xE3\x81\x93\xE3\x82\x8C");
        const bool hasKo = r.containsExact("\xED\x95\x98\xEB\x8B\xA4") && r.containsExact("\xEC\x82\xAC\xEB\x9E\x8C");
        const bool hasRu = r.containsExact("\xD1\x87\xD1\x82\xD0\xBE") && r.containsExact("\xD1\x8D\xD1\x82\xD0\xBE");
        const bool hasAr = r.containsExact("\xD9\x81\xD9\x8A") && r.containsExact("\xD9\x85\xD9\x86");
        const bool hasEl = r.containsExact("\xCE\xBA\xCE\xB1\xCE\xB9") && r.containsExact("\xCF\x84\xCE\xBF");
        const bool hasEn = r.containsExact("the") && r.containsExact("hello");
        const bool hasFr = r.containsExact("bonjour") && r.containsExact("avec");
        const bool hasDe = r.containsExact("nicht") && r.containsExact("aber");
        const bool hasEs = r.containsExact("hola") && r.containsExact("pero");
        const bool hasTr = r.containsExact("merhaba") && r.containsExact("i\xC3\xA7in");
        if (hasJa && !hasEn) return "ja";
        if (hasKo && !hasEn) return "ko";
        if (hasZh && !hasEn && !hasJa) return "zh";
        if (hasRu && !hasEn) return "ru";
        if (hasAr && !hasEn) return "ar";
        if (hasEl && !hasEn) return "el";
        if (hasEn && !hasZh && !hasFr && !hasDe && !hasEs && !hasTr) return "en";
        if (hasFr && !hasEn && !hasDe && !hasEs) return "fr";
        if (hasDe && !hasEn && !hasFr && !hasEs) return "de";
        if (hasEs && !hasEn && !hasFr && !hasDe) return "es";
        if (hasTr && !hasEn && !hasDe) return "tr";
        return {};
    };
    auto pushLoaded = [&](std::unique_ptr<IDictReader> reader, const char* fmt, const std::string& p) {
        std::string lang = inferHeadwordLang(*reader, p);
        next->push_back({ fmt, p, std::move(lang), std::move(reader) });
    };
    auto logSystemDicts = []() {
        auto names = listActiveSystemDictionaryNames();
        if (names.empty()) {
            logInfo("Enabled macOS System Dictionary (DictionaryServices)");
        } else {
            std::string joined;
            for (size_t k = 0; k < names.size(); ++k) {
                if (k > 0) joined += ", ";
                joined += names[k];
            }
            logInfo("Enabled macOS System Dictionary (" + std::to_string(names.size()) + " active: " + joined + ")");
        }
    };
    bool hasExplicitSystem = false;
    std::vector<std::string> seenSystemTokens;
    for (const auto& p : paths) {
        if (isMacSystemDictToken(p)) {
            if (!isSystemDictAvailable()) continue;
            if (std::find(seenSystemTokens.begin(), seenSystemTokens.end(), p) != seenSystemTokens.end()) continue;
            seenSystemTokens.push_back(p);
            const std::string specId = extractMacSystemDictId(p);
            if (auto sys = createSystemDictReader(accent, specId)) {
                if (specId.empty()) {
                    logSystemDicts();
                    next->push_back({ "System", p, "", std::move(sys) });
                } else {
                    std::string lang = inferHeadwordLang(*sys, p);
                    logInfo("Enabled macOS Dictionary: " + sys->name() + " [" + specId + "]");
                    next->push_back({ "System", p, std::move(lang), std::move(sys) });
                }
                hasExplicitSystem = true;
            }
            continue;
        }
        std::wstring wp = resolvePathW(p);
        if (endsWithI(p, ".hdict")) {
            auto r = std::make_unique<HdictReader>();
            if (r->open(wp)) pushLoaded(std::move(r), "HDICT", p);
            else logWarn("Could not open HDICT: " + p);
        } else if (endsWithI(p, ".ifo")) {
            auto r = std::make_unique<StarDictReader>();
            if (r->open(wp, accent)) pushLoaded(std::move(r), "StarDict", p);
            else logWarn("Could not open StarDict: " + p);
        } else if (endsWithI(p, ".mdx")) {
            auto r = std::make_unique<MdxReader>();
            if (r->open(wp, accent)) pushLoaded(std::move(r), "MDict", p);
            else logWarn("Could not open MDict: " + p);
        }
    }

    if (includeSystemDict && !hasExplicitSystem && isSystemDictAvailable()) {
        if (auto sys = createSystemDictReader(accent)) {
            // Place macOS System Dictionary (all active OS dictionaries) at front so definitions
            // stay rich and multilingual, while still combining with bundled dictionaries like ECDICT.
            logSystemDicts();
            next->insert(next->begin(), { "System", kMacSystemDictToken, "", std::move(sys) });
        }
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
    auto appendBlocksFrom = [](DictEntry& dst, const DictEntry& src) {
        auto pushUnique = [&](DictSourceBlock blk) {
            if (blk.fullSections.empty() && blk.senses.empty() && blk.rawFallback.empty()) return;
            for (const auto& existing : dst.dictBlocks) {
                if (existing.source == blk.source && existing.headword == blk.headword) return;
            }
            dst.dictBlocks.push_back(std::move(blk));
        };
        if (!src.dictBlocks.empty()) {
            for (const auto& blk : src.dictBlocks) pushUnique(blk);
        } else {
            DictSourceBlock blk;
            blk.source = src.source;
            blk.headwordLang = src.headwordLang;
            blk.headword = src.headword;
            blk.phonetic = src.phonetic;
            blk.tags = src.tags;
            blk.senses = src.senses;
            blk.enSenses = src.enSenses;
            blk.rawFallback = src.rawFallback;
            pushUnique(std::move(blk));
        }
    };

    const bool stopAfterFirstDict = firstMatchOnly_.load(std::memory_order_acquire);
    bool anyFound = false;
    bool havePrimaryNonStub = false;
    for (size_t i = 0; i < slots.size(); ++i) {
        if (!slots[i].reader) continue;
        // In First-Match (Primary + Backup) mode, once a primary dictionary produced a non-stub entry,
        // only probe backup slots if header phonetic or tags are still missing (never add backup dictBlocks).
        if (stopAfterFirstDict && havePrimaryNonStub &&
            !isMissingOrStubPhonetic(out.phonetic, out.headword) && !out.tags.empty()) {
            break;
        }
        std::vector<DictEntry> hits;
        if (!slots[i].reader->lookupAllExact(lowerKey, hits) || hits.empty()) continue;

        for (auto& h : hits) {
            if (h.headwordLang.empty() && !slots[i].headwordLang.empty()) {
                h.headwordLang = slots[i].headwordLang;
            }
            for (auto& blk : h.dictBlocks) {
                if (blk.headwordLang.empty() && !slots[i].headwordLang.empty()) {
                    blk.headwordLang = slots[i].headwordLang;
                }
            }
            if (!anyFound || (stopAfterFirstDict && !havePrimaryNonStub && !isPureInflectionStubEntry(h))) {
                std::vector<DictSourceBlock> initialBlocks = std::move(h.dictBlocks);
                out = std::move(h);
                out.dictBlocks.clear();
                if (!initialBlocks.empty()) {
                    for (auto& blk : initialBlocks) {
                        if (!blk.fullSections.empty() || !blk.senses.empty() || !blk.rawFallback.empty()) {
                            out.dictBlocks.push_back(std::move(blk));
                            if (stopAfterFirstDict) break;
                        }
                    }
                } else {
                    appendBlocksFrom(out, out);
                }
                anyFound = true;
                havePrimaryNonStub = !isPureInflectionStubEntry(out);
            } else {
                if (isMissingOrStubPhonetic(out.phonetic, out.headword) &&
                    !isMissingOrStubPhonetic(h.phonetic, out.headword)) {
                    out.phonetic = h.phonetic;
                }
                if (out.tags.empty() && !h.tags.empty()) {
                    out.tags = h.tags;
                }
                if (!(stopAfterFirstDict && havePrimaryNonStub)) {
                    appendBlocksFrom(out, h);
                }
            }
        }
    }

    if (anyFound) {
        // If primary hit had a lemma (e.g. "sinicizing" -> "Sinicize"), also borrow missing phonetic/tags
        // or secondary dictionary hits on that lemma if none matched the exact inflected key.
        const bool needPhon = isMissingOrStubPhonetic(out.phonetic, out.headword);
        const bool needTags = out.tags.empty();
        if ((needPhon || needTags) && !out.lemma.empty()) {
            std::string lemmaKey = toLowerUtf8(out.lemma, false);
            if (!lemmaKey.empty() && lemmaKey != lowerKey) {
                for (size_t j = 0; j < slots.size(); ++j) {
                    if (!slots[j].reader) continue;
                    DictEntry aux;
                    if (!slots[j].reader->lookupExact(lemmaKey, aux)) continue;
                    if (isMissingOrStubPhonetic(out.phonetic, out.headword) &&
                        !isMissingOrStubPhonetic(aux.phonetic, out.headword)) {
                        out.phonetic = std::move(aux.phonetic);
                    }
                    if (out.tags.empty() && !aux.tags.empty()) {
                        out.tags = std::move(aux.tags);
                    }
                    if (!isMissingOrStubPhonetic(out.phonetic, out.headword) && !out.tags.empty()) {
                        break;
                    }
                }
            }
        }
        return true;
    }

    if (slots.empty() && lookupBuiltinFallback(lowerKey, out)) {
        appendBlocksFrom(out, out);
        return true;
    }
    return false;
}

bool containsBuiltinFallback(const std::string& lowerKey) {
    DictEntry dummy;
    return lookupBuiltinFallback(lowerKey, dummy);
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

    auto enrichWithLemma = [&](DictEntry& hit, const std::vector<std::string>& lemmaCands) {
        const bool isStub = isPureInflectionStubEntry(hit);
        const std::string lowHw = toLowerUtf8(hit.headword, false);
        std::vector<std::string> tryKeys;
        if (!hit.lemma.empty()) {
            std::string lowLem = toLowerUtf8(hit.lemma, false);
            if (lowLem != lowHw) tryKeys.push_back(std::move(lowLem));
        }
        if (isStub) {
            for (size_t k = 1; k < lemmaCands.size(); ++k) {
                if (lemmaCands[k] != lowHw &&
                    std::find(tryKeys.begin(), tryKeys.end(), lemmaCands[k]) == tryKeys.end()) {
                    tryKeys.push_back(lemmaCands[k]);
                }
            }
        }
        for (const auto& lk : tryKeys) {
            DictEntry baseHit;
            if (!lookupExactAcrossDicts(*slots, lk, baseHit)) continue;
            if (isPureInflectionStubEntry(baseHit)) continue;
            if (hit.tags.empty() && !baseHit.tags.empty()) hit.tags = baseHit.tags;
            if (isStub && !baseHit.senses.empty()) {
                hit.senses = baseHit.senses;
                hit.enSenses = baseHit.enSenses;
                hit.lemma = baseHit.headword;
                if (isMissingOrStubPhonetic(hit.phonetic, hit.headword) && !baseHit.phonetic.empty()) {
                    hit.phonetic = baseHit.phonetic;
                }
                if (!baseHit.dictBlocks.empty()) hit.dictBlocks = baseHit.dictBlocks;
            }
            return;
        }
    };

    auto tryCandidates = [&](const std::vector<std::string>& cands, const std::string& fallbackHw, DictEntry& hit) {
        for (size_t i = 0; i < cands.size(); ++i) {
            if (!lookupExactAcrossDicts(*slots, cands[i], hit)) continue;
            hit.queriedWord = rawWord;
            if (i == 0) enrichWithLemma(hit, cands);
            else { hit.lemma = hit.headword; hit.headword = fallbackHw; }
            return true;
        }
        return false;
    };

    DictEntry hit;
    const bool matched = tryCandidates(candidates, rawWord, hit);

    if (!matched) {
        const std::string& exactLower = candidates[0];
        size_t dash = exactLower.find('-');
        if (dash != std::string::npos && dash > 1) {
            std::string noDash;
            for (char c : exactLower) if (c != '-') noDash.push_back(c);
            if (tryCandidates(generateLemmaCandidates(noDash), noDash, hit)) return hit;
        }
    }

    // Fast (<0.3ms) in-memory orthographic neighbor retrieval for LLM contextual typo disambiguation
    // when an alphabetic Latin word missed all dictionaries (or only collided with an ALL-CAPS acronym like "TEH").
    auto isAllCapsAcronymHw = [](const std::string& hw) {
        if (hw.size() < 3) return false;
        int up = 0;
        for (unsigned char c : hw) {
            if (c >= 0x80 || (c >= 'a' && c <= 'z')) return false;
            if (c >= 'A' && c <= 'Z') ++up;
        }
        return up >= 3;
    };
    bool plainAlphaNoCamel = (trimmed.size() >= 3 && trimmed.size() <= 15);
    bool hasLower = false;
    for (size_t i = 0; i < trimmed.size() && plainAlphaNoCamel; ++i) {
        const unsigned char c = static_cast<unsigned char>(trimmed[i]);
        if (c >= 'a' && c <= 'z') hasLower = true;
        else if (c >= 'A' && c <= 'Z') { if (i > 0 && hasLower) plainAlphaNoCamel = false; }
        else plainAlphaNoCamel = false;
    }
    const bool needSuggestions = plainAlphaNoCamel && hasLower && !slots->empty() &&
                                 (!matched || isAllCapsAcronymHw(hit.headword));
    if (needSuggestions) {
        const std::string w = toLowerAscii(trimmed);
        auto hasLocalExact = [&](const std::string& key) -> bool {
            for (const auto& s : *slots) {
                if (s.format != "System" && s.reader && s.reader->containsExact(key)) return true;
            }
            return false;
        };
        std::unordered_map<std::string, int> candDist;
        auto probe = [&](const std::string& cand, int d) {
            if (cand.size() < 3 || cand == w) return;
            auto it = candDist.find(cand);
            if (it != candDist.end()) {
                if (d < it->second) it->second = d;
                return;
            }
            if (hasLocalExact(cand)) candDist.emplace(cand, d);
        };

        std::vector<std::string> dels, swaps;
        dels.reserve(w.size());
        swaps.reserve(w.size());
        for (size_t i = 0; i < w.size(); ++i) {
            std::string d = w.substr(0, i) + w.substr(i + 1);
            probe(d, 1);
            dels.push_back(std::move(d));
        }
        for (size_t i = 0; i + 1 < w.size(); ++i) {
            if (w[i] == w[i + 1]) continue;
            std::string t = w;
            std::swap(t[i], t[i + 1]);
            probe(t, 1);
            swaps.push_back(std::move(t));
        }
        for (size_t i = 0; i < w.size(); ++i) {
            std::string sub = w;
            for (char ch = 'a'; ch <= 'z'; ++ch) {
                if (ch == w[i]) continue;
                sub[i] = ch;
                probe(sub, 1);
            }
        }
        for (size_t i = 0; i <= w.size(); ++i) {
            std::string ins = w.substr(0, i) + "a" + w.substr(i);
            for (char ch = 'a'; ch <= 'z'; ++ch) {
                ins[i] = ch;
                probe(ins, 1);
            }
        }

        if (w.size() >= 4 && w.size() <= 14) {
            auto expandOneStep = [&](const std::string& base) {
                for (size_t i = 0; i <= base.size(); ++i) {
                    std::string ins = base.substr(0, i) + "a" + base.substr(i);
                    for (char ch = 'a'; ch <= 'z'; ++ch) {
                        ins[i] = ch;
                        probe(ins, 2);
                    }
                }
                for (size_t i = 0; i < base.size(); ++i) {
                    std::string sub = base;
                    for (char ch = 'a'; ch <= 'z'; ++ch) {
                        if (ch == base[i]) continue;
                        sub[i] = ch;
                        probe(sub, 2);
                    }
                    if (base.size() >= 4) probe(base.substr(0, i) + base.substr(i + 1), 2);
                }
                for (size_t i = 0; i + 1 < base.size(); ++i) {
                    if (base[i] == base[i + 1]) continue;
                    std::string t = base;
                    std::swap(t[i], t[i + 1]);
                    probe(t, 2);
                }
            };
            for (const auto& d : dels) expandOneStep(d);
            for (const auto& t : swaps) expandOneStep(t);
        }

        std::string sortedW = w;
        std::sort(sortedW.begin(), sortedW.end());
        struct ScoredSug { int score; std::string word; };
        std::vector<ScoredSug> scored;
        scored.reserve(candDist.size());
        for (const auto& [cand, d] : candDist) {
            DictEntry ce;
            if (!lookupExactAcrossDicts(*slots, cand, ce) || !ce.found || isPureInflectionStubEntry(ce)) continue;
            if (isAllCapsAcronymHw(ce.headword)) continue;
            int sc = (d == 1) ? 100 : 55;
            if (!ce.tags.empty()) sc += 45;
            if (!ce.phonetic.empty()) sc += 20;
            if (!cand.empty() && cand[0] == w[0]) sc += 15;
            if (cand.size() == w.size()) {
                sc += 10;
                std::string sortedC = cand;
                std::sort(sortedC.begin(), sortedC.end());
                if (sortedC == sortedW) sc += 35;
            }
            scored.push_back({ sc, cand });
        }
        std::sort(scored.begin(), scored.end(), [](const ScoredSug& a, const ScoredSug& b) {
            return (a.score != b.score) ? (a.score > b.score) : (a.word < b.word);
        });
        std::vector<std::string>& dstSug = matched ? hit.spellingSuggestions : result.spellingSuggestions;
        for (size_t i = 0; i < std::min<size_t>(3, scored.size()); ++i) {
            dstSug.push_back(std::move(scored[i].word));
        }
    }

    return matched ? hit : result;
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

bool DictManager::hasSystemDictionary() const {
    auto slots = snapshotSlots();
    for (const auto& s : *slots) {
        if (s.format == "System") return true;
    }
    return false;
}

bool DictManager::containsWord(const std::string& rawWord) const {
    auto slots = snapshotSlots();
    auto candidates = generateLemmaCandidates(rawWord);
    if (candidates.empty()) return false;

    auto containsKey = [&](const std::string& lowerKey) -> bool {
        if (lowerKey.empty()) return false;
        // Probe local memory-mapped / indexed file dictionaries first (~50ns) before any OS dictionary IPC.
        for (const auto& s : *slots) {
            if (s.format != "System" && s.reader && s.reader->containsExact(lowerKey)) return true;
        }
        for (const auto& s : *slots) {
            if (s.format == "System" && s.reader && s.reader->containsExact(lowerKey)) return true;
        }
        return slots->empty() && containsBuiltinFallback(lowerKey);
    };

    for (const auto& cand : candidates) {
        if (containsKey(cand)) return true;
    }

    const std::string& exactLower = candidates[0];
    size_t dash = exactLower.find('-');
    if (dash != std::string::npos && dash > 1) {
        std::string noDash;
        for (char c : exactLower) if (c != '-') noDash.push_back(c);
        for (const auto& cand : generateLemmaCandidates(noDash)) {
            if (containsKey(cand)) return true;
        }
    }
    return false;
}

bool DictManager::hasLocalOfflineEntry(const std::string& rawWord) const {
    auto slots = snapshotSlots();
    std::string trimmed = trimAscii(rawWord);
    std::string key = toLowerUtf8(trimmed, false);
    if (key.empty()) return false;
    std::string keyTr = toLowerUtf8(trimmed, true);
    for (const auto& s : *slots) {
        if (s.format == "System" || !s.reader) continue;
        if (s.reader->containsExact(key)) return true;
        if (keyTr != key && s.reader->containsExact(keyTr)) return true;
    }
    return false;
}

} // namespace hoverdict
