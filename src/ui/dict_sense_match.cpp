#include "ui/dict_sense_match.h"

#include "ai/ai_decision.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>
#include <vector>

namespace hoverdict {
namespace ui {

namespace {

std::string canonicalPosFamily(const std::string& raw) {
    std::string low = toLowerAscii(trimAscii(raw));
    while (!low.empty() && (low.front() == '[' || low.front() == '(')) low.erase(low.begin());
    while (!low.empty() && (low.back() == ']' || low.back() == ')' || low.back() == '.' || low.back() == ',')) low.pop_back();
    low = trimAscii(low);
    if (low == "n" || low == "noun" || low == "c" || low == "u") return "n";
    if (low == "v" || low == "vt" || low == "vi" || low == "v.t" || low == "v.i" ||
        low == "verb" || low == "aux" || low == "modal") return "v";
    if (low == "adj" || low == "a" || low == "adjective") return "adj";
    if (low == "adv" || low == "ad" || low == "adverb") return "adv";
    if (low == "prep" || low == "preposition") return "prep";
    if (low == "conj" || low == "conjunction") return "conj";
    if (low == "pron" || low == "pronoun") return "pron";
    if (low == "int" || low == "interj" || low == "exclamation" || low == "interjection") return "int";
    if (low == "det" || low == "art" || low == "determiner" || low == "article") return "det";
    if (low == "num" || low == "numeral" || low == "number") return "num";
    if (low == "mw" || low == "measure word" || low == "classifier") return "mw";
    return {};
}

std::string canonicalSubPos(const std::string& raw) {
    std::string low = toLowerAscii(trimAscii(raw));
    if (low.find("vt") != std::string::npos) return "vt";
    if (low.find("vi") != std::string::npos) return "vi";
    return {};
}

// Strips leading POS prefix (e.g. "v. 录制；录音" -> outPosFamily="v", outSubPos="", returns "录制；录音").
std::string stripLeadingPosTag(const std::string& s, std::string& outPosFamily, std::string& outSubPos) {
    std::string t = trimAscii(s);
    if (t.empty()) return t;

    size_t sp = 0;
    while (sp < t.size() && sp < 14 && static_cast<unsigned char>(t[sp]) > 0x20) ++sp;
    if (sp > 0 && sp < t.size()) {
        std::string head = t.substr(0, sp);
        if (!head.empty() && (head.back() == '.' || (head.front() == '(' && head.back() == ')') ||
                              (head.front() == '[' && head.back() == ']'))) {
            std::string fam = canonicalPosFamily(head);
            if (!fam.empty()) {
                outPosFamily = fam;
                outSubPos = canonicalSubPos(head);
                return trimAscii(t.substr(sp + 1));
            }
        }
    }
    return t;
}

// Infers a gentle syntactic POS hint ("n" vs "v") around the highlighted English word in `sentence`
// strictly as a tie-breaker when `contextMeaning` omitted an explicit POS prefix.
std::string inferSentencePosCue(const HighlightedText& sentence) {
    if (sentence.text.empty() || sentence.highlights.empty()) return {};
    const auto& sp = sentence.highlights.front();
    if (sp.start == 0 || sp.start > sentence.text.size()) return {};

    size_t endPrev = sp.start;
    while (endPrev > 0 && sentence.text[endPrev - 1] == ' ') --endPrev;
    size_t startPrev = endPrev;
    while (startPrev > 0 && ((sentence.text[startPrev - 1] >= 'A' && sentence.text[startPrev - 1] <= 'Z') ||
                             (sentence.text[startPrev - 1] >= 'a' && sentence.text[startPrev - 1] <= 'z') ||
                             sentence.text[startPrev - 1] == '\'')) {
        --startPrev;
    }
    if (startPrev == endPrev) return {};
    std::string prev = toLowerAscii(sentence.text.substr(startPrev, endPrev - startPrev));

    // Look at the next character/word to avoid mistaking "the record broken" or "a record speed" adj modifier:
    // determiner directly before target strongly rules out finite verb.
    static constexpr const char* kVerbAux[] = {
        "to", "will", "would", "can", "could", "should", "must", "may", "might",
        "did", "didn't", "don't", "doesn't", "let's", "please"
    };
    for (const char* v : kVerbAux) {
        if (prev == v) return "v";
    }
    static constexpr const char* kDet[] = {
        "the", "a", "an", "this", "that", "these", "those",
        "my", "your", "his", "her", "its", "our", "their"
    };
    for (const char* d : kDet) {
        if (prev == d) return "n";
    }
    return {};
}

// Removes leading sense numbers ("1. ", "2 "), "/ipa/ ", and "[C]" / "[vt., vi.]" bracket tags.
std::string stripLeadingSenseChrome(const std::string& raw, std::string& ioSubPos) {
    std::string s = trimAscii(raw);
    size_t i = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    if (i > 0 && i < s.size() && (s[i] == '.' || s[i] == ')' || s[i] == ' ')) {
        if (s[i] == '.' || s[i] == ')') ++i;
        while (i < s.size() && s[i] == ' ') ++i;
        s.erase(0, i);
    }
    // Strip leading "/ipa/ "
    if (!s.empty() && s.front() == '/') {
        size_t s2 = s.find('/', 1);
        if (s2 != std::string::npos && s2 < 40) {
            s = trimAscii(s.substr(s2 + 1));
        }
    }
    // Strip leading "[...]" grammar/register tags while harvesting vt./vi. cues
    while (!s.empty() && s.front() == '[') {
        size_t rb = s.find(']');
        if (rb == std::string::npos || rb > 36) break;
        if (ioSubPos.empty()) ioSubPos = canonicalSubPos(s.substr(1, rb - 1));
        s = trimAscii(s.substr(rb + 1));
    }
    return s;
}

// Produces two normalized variants of a gloss clause:
// 1) `stripped`: parenthetical notes (...)/(（...）) completely removed ("（尤指体育）最高纪录" -> "最高纪录")
// 2) `unwrapped`: short inline optional chars unwrapped ("录（音）" -> "录音")
void buildParenVariants(const std::string& src, std::string& outStripped, std::string& outUnwrapped) {
    outStripped.clear();
    outUnwrapped.clear();
    size_t i = 0;
    while (i < src.size()) {
        bool asciiOpen = (src[i] == '(');
        bool fullOpen = (i + 2 < src.size() &&
                         static_cast<unsigned char>(src[i]) == 0xEF &&
                         static_cast<unsigned char>(src[i + 1]) == 0xBC &&
                         static_cast<unsigned char>(src[i + 2]) == 0x88); // （
        if (!asciiOpen && !fullOpen) {
            outStripped.push_back(src[i]);
            outUnwrapped.push_back(src[i]);
            ++i;
            continue;
        }
        const size_t openLen = asciiOpen ? 1 : 3;
        size_t closePos = std::string::npos;
        size_t closeLen = 0;
        for (size_t k = i + openLen; k < src.size(); ++k) {
            if (asciiOpen && src[k] == ')') { closePos = k; closeLen = 1; break; }
            if (fullOpen && k + 2 < src.size() &&
                static_cast<unsigned char>(src[k]) == 0xEF &&
                static_cast<unsigned char>(src[k + 1]) == 0xBC &&
                static_cast<unsigned char>(src[k + 2]) == 0x89) { // ）
                closePos = k;
                closeLen = 3;
                break;
            }
        }
        if (closePos == std::string::npos) {
            outStripped.push_back(src[i]);
            outUnwrapped.push_back(src[i]);
            ++i;
            continue;
        }
        std::string inner = trimAscii(src.substr(i + openLen, closePos - (i + openLen)));
        // Short optional morpheme like "录（音）" or "（使）停止" (<= 6 UTF-8 bytes = 1-2 CJK chars)
        if (!inner.empty() && inner.size() <= 6) {
            outUnwrapped += inner;
        }
        i = closePos + closeLen;
    }
    outStripped = trimAscii(collapseSpacesUtf8(outStripped, false));
    outUnwrapped = trimAscii(collapseSpacesUtf8(outUnwrapped, false));
}

std::vector<std::string> splitSenseClauses(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for (size_t i = 0; i < text.size(); ) {
        char c = text[i];
        if (c == ';' || c == ',' || c == '/') {
            std::string t = trimAscii(cur);
            if (!t.empty()) out.push_back(std::move(t));
            cur.clear();
            ++i;
            continue;
        }
        // Full-width '；' (EF BC 9B), '，' (EF BC 8C), '、' (E3 80 81)
        if (i + 2 < text.size()) {
            const unsigned char b0 = static_cast<unsigned char>(text[i]);
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
            if ((b0 == 0xEF && b1 == 0xBC && (b2 == 0x9B || b2 == 0x8C)) ||
                (b0 == 0xE3 && b1 == 0x80 && b2 == 0x81)) {
                std::string t = trimAscii(cur);
                if (!t.empty()) out.push_back(std::move(t));
                cur.clear();
                i += 3;
                continue;
            }
        }
        cur.push_back(text[i++]);
    }
    std::string t = trimAscii(cur);
    if (!t.empty()) out.push_back(std::move(t));
    return out;
}

bool isCjkStopCharCp(uint32_t cp) {
    // Grammatical particles & dictionary gloss meta-characters ("的", "地", "得", "了", "着", "过", "之", "与", "或", "及", "等", "某")
    switch (cp) {
        case 0x7684: case 0x5730: case 0x5F97: case 0x4E86:
        case 0x7740: case 0x8FC7: case 0x4E4B: case 0x4E0E:
        case 0x6216: case 0x53CA: case 0x7B49: case 0x67D0:
            return true;
        default:
            return false;
    }
}

bool isEnglishStopword(const std::string& w) {
    static constexpr const char* kStops[] = {
        "a", "an", "the", "of", "to", "in", "on", "at", "by", "for", "with", "from",
        "or", "and", "as", "be", "is", "are", "was", "were", "been", "being",
        "that", "this", "which", "who", "whom", "it", "its", "into", "up", "out",
        "off", "over", "about", "than", "so", "can", "may", "used", "esp", "especially",
        "particular", "particularly", "usu", "usually", "sth", "sb", "someone", "something",
        "one", "ones", "person", "thing", "things", "etc", "have", "has", "had", "make", "made"
    };
    for (const char* s : kStops) {
        if (w == s) return true;
    }
    return false;
}

std::string stemLatinToken(std::string w) {
    if (w.size() >= 6 && w.compare(w.size() - 3, 3, "ing") == 0) {
        w.resize(w.size() - 3);
        if (w.size() >= 3 && w[w.size() - 1] == w[w.size() - 2]) w.pop_back();
        return w;
    }
    if (w.size() >= 5 && w.compare(w.size() - 3, 3, "ies") == 0) {
        w.resize(w.size() - 3);
        w.push_back('y');
        return w;
    }
    if (w.size() >= 5 && w.compare(w.size() - 2, 2, "ed") == 0) {
        w.resize(w.size() - 2);
        return w;
    }
    if (w.size() >= 5 && w.compare(w.size() - 2, 2, "ly") == 0) {
        w.resize(w.size() - 2);
        return w;
    }
    if (w.size() >= 5 && w.compare(w.size() - 2, 2, "es") == 0) {
        w.resize(w.size() - 2);
        return w;
    }
    if (w.size() >= 4 && w.back() == 's' && w[w.size() - 2] != 's') {
        w.pop_back();
        return w;
    }
    if (w.size() >= 5 && w.back() == 'e') {
        w.pop_back();
    }
    return w;
}

struct ExtractedFeatures {
    std::vector<std::string> clauses;
    std::vector<uint32_t> cjkChars;
    std::vector<uint64_t> cjkBigrams;
    std::vector<std::string> wordStems;
};

ExtractedFeatures extractTextFeatures(const std::string& rawText, const std::string& excludeHeadwordStem) {
    ExtractedFeatures f;
    if (rawText.empty()) return f;

    for (const auto& rawCl : splitSenseClauses(rawText)) {
        std::string s1, s2;
        buildParenVariants(rawCl, s1, s2);
        for (const std::string& cand : { s1, s2 }) {
            std::string low = toLowerUtf8(trimAscii(cand), false);
            if (!low.empty() && std::find(f.clauses.begin(), f.clauses.end(), low) == f.clauses.end()) {
                f.clauses.push_back(std::move(low));
            }
        }
    }

    std::string stripped, unwrapped;
    buildParenVariants(rawText, stripped, unwrapped);

    auto scanFeaturesFrom = [&](const std::string& scanStr) {
        uint32_t prevCjk = 0;
        std::string curWord;
        auto flushWord = [&]() {
            if (curWord.empty()) return;
            std::string low = toLowerUtf8(curWord, false);
            curWord.clear();
            if (countUtf8Codepoints(low) < 2 || isEnglishStopword(low)) return;
            std::string st = stemLatinToken(low);
            if (st.empty() || (!excludeHeadwordStem.empty() && st == excludeHeadwordStem)) return;
            if (std::find(f.wordStems.begin(), f.wordStems.end(), st) == f.wordStems.end()) {
                f.wordStems.push_back(std::move(st));
            }
        };

        for (size_t pos = 0; pos < scanStr.size(); ) {
            size_t b0 = pos;
            uint32_t cp = decodeUtf8Codepoint(scanStr, pos);
            if (isCjkIdeographCp(cp)) {
                flushWord();
                if (isCjkStopCharCp(cp)) {
                    prevCjk = 0;
                    continue;
                }
                if (std::find(f.cjkChars.begin(), f.cjkChars.end(), cp) == f.cjkChars.end()) {
                    f.cjkChars.push_back(cp);
                }
                if (prevCjk != 0) {
                    uint64_t bg = (static_cast<uint64_t>(prevCjk) << 32) | static_cast<uint64_t>(cp);
                    if (std::find(f.cjkBigrams.begin(), f.cjkBigrams.end(), bg) == f.cjkBigrams.end()) {
                        f.cjkBigrams.push_back(bg);
                    }
                }
                prevCjk = cp;
            } else if (isUnicodeLetterCp(cp) && !isKanaCp(cp)) {
                prevCjk = 0;
                curWord.append(scanStr, b0, pos - b0);
            } else {
                flushWord();
                prevCjk = 0;
            }
        }
        flushWord();
    };

    if (!unwrapped.empty()) scanFeaturesFrom(unwrapped);
    if (rawText != unwrapped) scanFeaturesFrom(rawText);
    return f;
}

double scoreFeatureOverlap(const ExtractedFeatures& query,
                           const ExtractedFeatures& cand,
                           double weight) {
    if (query.clauses.empty() && query.cjkChars.empty() && query.wordStems.empty()) return 0.0;
    double score = 0.0;

    // 1. Exact & substring clause match against definition sense clauses
    double bestClauseBonus = 0.0;
    for (const auto& qc : query.clauses) {
        if (qc.empty()) continue;
        const size_t qcCps = countUtf8Codepoints(qc);
        for (const auto& dc : cand.clauses) {
            if (dc.empty()) continue;
            if (qc == dc) {
                bestClauseBonus = std::max(bestClauseBonus, 5.2);
            } else if (qcCps >= 2 && countUtf8Codepoints(dc) >= 2) {
                if (dc.find(qc) != std::string::npos || qc.find(dc) != std::string::npos) {
                    bestClauseBonus = std::max(bestClauseBonus, 3.1);
                }
            }
        }
    }
    score += bestClauseBonus;

    // 2. CJK bigram & character overlap (normalized by sqrt of candidate length to prefer crisp exact matches)
    if (!query.cjkBigrams.empty() && !cand.cjkBigrams.empty()) {
        int bgHits = 0;
        for (uint64_t bg : query.cjkBigrams) {
            if (std::find(cand.cjkBigrams.begin(), cand.cjkBigrams.end(), bg) != cand.cjkBigrams.end()) {
                ++bgHits;
            }
        }
        if (bgHits > 0) {
            double norm = std::sqrt(static_cast<double>(std::max<size_t>(2, cand.cjkBigrams.size())));
            score += (2.4 * bgHits) / norm;
        }
    }
    if (!query.cjkChars.empty() && !cand.cjkChars.empty()) {
        int chHits = 0;
        for (uint32_t cp : query.cjkChars) {
            if (std::find(cand.cjkChars.begin(), cand.cjkChars.end(), cp) != cand.cjkChars.end()) {
                ++chHits;
            }
        }
        if (chHits > 0) {
            double norm = std::sqrt(static_cast<double>(std::max<size_t>(2, cand.cjkChars.size())));
            score += (1.1 * chHits) / norm;
        }
    }

    // 3. Alphabetic stem overlap
    if (!query.wordStems.empty() && !cand.wordStems.empty()) {
        int stHits = 0;
        for (const auto& st : query.wordStems) {
            if (std::find(cand.wordStems.begin(), cand.wordStems.end(), st) != cand.wordStems.end()) {
                ++stHits;
            }
        }
        if (stHits > 0) {
            double norm = std::sqrt(static_cast<double>(std::max<size_t>(2, cand.wordStems.size())));
            score += (2.3 * stHits) / norm;
        }
    }

    return score * weight;
}

void mergeFeaturesInto(ExtractedFeatures& dst, const ExtractedFeatures& src) {
    for (const auto& cl : src.clauses) {
        if (std::find(dst.clauses.begin(), dst.clauses.end(), cl) == dst.clauses.end()) dst.clauses.push_back(cl);
    }
    for (uint32_t cp : src.cjkChars) {
        if (std::find(dst.cjkChars.begin(), dst.cjkChars.end(), cp) == dst.cjkChars.end()) dst.cjkChars.push_back(cp);
    }
    for (uint64_t bg : src.cjkBigrams) {
        if (std::find(dst.cjkBigrams.begin(), dst.cjkBigrams.end(), bg) == dst.cjkBigrams.end()) dst.cjkBigrams.push_back(bg);
    }
    for (const auto& st : src.wordStems) {
        if (std::find(dst.wordStems.begin(), dst.wordStems.end(), st) == dst.wordStems.end()) dst.wordStems.push_back(st);
    }
}

ExtractedFeatures extractSentenceContextFeatures(const HighlightedText& sentence, const std::string& hwStem) {
    if (sentence.text.empty()) return {};
    std::string masked = sentence.text;
    for (const auto& sp : sentence.highlights) {
        if (sp.start + sp.length <= masked.size()) {
            std::fill(masked.begin() + sp.start, masked.begin() + sp.start + sp.length, ' ');
        }
    }
    return extractTextFeatures(masked, hwStem);
}

} // namespace

void applyAiSenseMatchesToCardModel(DictCardModel& model,
                                    const DictEntry& entry,
                                    const AiExplainResult& ai,
                                    const std::string& targetLang) {
    for (auto& vb : model.blocks) {
        vb.matchedLineIdx = -1;
        vb.matchedReelIdx = -1;
    }
    if (!ai.ok || model.blocks.empty()) return;
    if (ai.contextMeaning.empty() && ai.translation.highlights.empty() && ai.matchedSenseIdx < 0) return;

    const std::string hwStem = stemLatinToken(toLowerUtf8(model.headword, false));

    // Extract AI query signals once across all blocks
    std::string aiPosFam, aiSubPos;
    const std::string cleanCtxMeaning = stripLeadingPosTag(ai.contextMeaning, aiPosFam, aiSubPos);
    const ExtractedFeatures ctxFeat = extractTextFeatures(cleanCtxMeaning, hwStem);

    std::string trHlJoined;
    for (const auto& sp : ai.translation.highlights) {
        if (sp.start + sp.length <= ai.translation.text.size()) {
            std::string piece = trimAscii(ai.translation.text.substr(sp.start, sp.length));
            if (!piece.empty()) {
                if (!trHlJoined.empty()) trHlJoined += " ; ";
                trHlJoined += piece;
            }
        }
    }
    const ExtractedFeatures trFeat = extractTextFeatures(trHlJoined, hwStem);

    std::string decPosFam;
    ExtractedFeatures decFeat;
    if (ai.matchedSenseIdx >= 0) {
        auto decSenses = extractSenseCandidatesFromDict(
            entry, targetLang.empty() ? "Simplified Chinese" : targetLang, 10);
        if (static_cast<size_t>(ai.matchedSenseIdx) < decSenses.size()) {
            const auto& chosen = decSenses[static_cast<size_t>(ai.matchedSenseIdx)];
            decPosFam = canonicalPosFamily(chosen.pos);
            decFeat = extractTextFeatures(chosen.gloss, hwStem);
        }
    }

    const std::string effectivePosFam = !aiPosFam.empty() ? aiPosFam : decPosFam;
    const std::string sentencePosCue = effectivePosFam.empty() ? inferSentencePosCue(ai.sentence) : std::string{};
    const ExtractedFeatures sentCtxFeat = extractSentenceContextFeatures(ai.sentence, hwStem);

    const auto srcBlocks = normalizeDictSourceBlocks(entry);

    struct CandDef {
        size_t fullIdx = 0;
        size_t reelIdx = 0;
        std::string posFam;
        std::string subPos;
        ExtractedFeatures headFeat;
        ExtractedFeatures tailFeat;
        ExtractedFeatures childFeat;
    };
    struct PreparedBlock {
        size_t modelBlockIdx = 0;
        std::vector<CandDef> cands;
        int winnerIdx = -1;
    };
    std::vector<PreparedBlock> prepared;
    prepared.reserve(model.blocks.size());

    for (size_t mbi = 0; mbi < model.blocks.size(); ++mbi) {
        const auto& vb = model.blocks[mbi];
        if (vb.blockIndex >= srcBlocks.size()) continue;
        const auto fullLines = buildFullLinesForDictBlock(srcBlocks[vb.blockIndex], vb.altHeadword);

        PreparedBlock pb;
        pb.modelBlockIdx = mbi;
        std::string activePosFam;
        std::string activeSubPos;
        size_t curReelIdx = 0;

        for (size_t fi = 0; fi < fullLines.size(); ++fi) {
            const auto& ln = fullLines[fi];
            if (ln.kind == DictLineKind::AppendixHeading) break;
            if (!ln.pos.empty()) {
                activePosFam = canonicalPosFamily(ln.pos);
                activeSubPos = canonicalSubPos(ln.pos);
            }
            if (ln.kind == DictLineKind::Example || ln.kind == DictLineKind::SubSense) {
                if (!pb.cands.empty()) {
                    std::string exJoined = ln.text;
                    if (!ln.secondaryText.empty()) exJoined += " ; " + ln.secondaryText;
                    mergeFeaturesInto(pb.cands.back().childFeat, extractTextFeatures(exJoined, hwStem));
                }
                continue;
            }
            if (ln.kind != DictLineKind::Definition) continue;

            CandDef cd;
            cd.fullIdx = fi;
            cd.reelIdx = curReelIdx++;
            cd.posFam = activePosFam;
            cd.subPos = activeSubPos;
            if (!ln.metaTag.empty()) {
                std::string metaSub = canonicalSubPos(ln.metaTag);
                if (!metaSub.empty()) cd.subPos = std::move(metaSub);
            }

            std::string body = stripLeadingSenseChrome(ln.text, cd.subPos);
            std::string headPart = body;
            std::string tailPart = ln.secondaryText;
            if (tailPart.empty()) {
                size_t sep = body.find("  \xC2\xB7  ");
                size_t sepLen = 6;
                if (sep == std::string::npos) {
                    sep = body.find(" \xE2\x80\x94 ");
                    sepLen = 5;
                }
                if (sep != std::string::npos) {
                    headPart = trimAscii(body.substr(0, sep));
                    tailPart = trimAscii(body.substr(sep + sepLen));
                }
            }
            cd.headFeat = extractTextFeatures(headPart, hwStem);
            // Also extract raw parenthetical English cues (e.g. "(on tape, video, CD)", "(of river, lake)")
            // into tailFeat so bilingual Oxford EN-ZH entries bridge cleanly to monolingual English dictionaries.
            mergeFeaturesInto(cd.tailFeat, extractTextFeatures(ln.text, hwStem));
            if (!tailPart.empty()) mergeFeaturesInto(cd.tailFeat, extractTextFeatures(tailPart, hwStem));
            pb.cands.push_back(std::move(cd));
        }

        if (pb.cands.size() >= 2) {
            prepared.push_back(std::move(pb));
        }
    }

    auto computePosAdj = [&](const CandDef& cd) -> double {
        double posAdj = 0.0;
        if (!effectivePosFam.empty() && !cd.posFam.empty()) {
            if (cd.posFam == effectivePosFam) {
                posAdj += 2.1;
                if (!aiSubPos.empty() && !cd.subPos.empty() && cd.subPos == aiSubPos) posAdj += 0.45;
            } else {
                posAdj -= 1.75;
            }
        } else if (!sentencePosCue.empty() && !cd.posFam.empty()) {
            if (cd.posFam == sentencePosCue || (sentencePosCue == "n" && cd.posFam == "adj")) {
                posAdj += 0.65;
            }
        }
        return posAdj;
    };

    // Pass 1: Direct AI lexical match + harvest cross-dictionary semantic bridge features
    ExtractedFeatures bridgedFeat;
    bool hasBridge = false;

    for (const auto& blk : srcBlocks) {
        for (const auto& s : blk.senses) {
            if (s.zh.empty() || s.en.empty()) continue;
            if (!effectivePosFam.empty() && !s.pos.empty() && canonicalPosFamily(s.pos) != effectivePosFam) continue;
            ExtractedFeatures zhF = extractTextFeatures(s.zh, hwStem);
            if (scoreFeatureOverlap(ctxFeat, zhF, 1.0) >= 2.2 || scoreFeatureOverlap(trFeat, zhF, 1.0) >= 2.2) {
                mergeFeaturesInto(bridgedFeat, extractTextFeatures(s.en, hwStem));
                hasBridge = true;
            }
        }
    }

    for (auto& pb : prepared) {
        int bestIdx = -1;
        double bestScore = -1e9;
        double bestLexical = 0.0;
        for (size_t ci = 0; ci < pb.cands.size(); ++ci) {
            const auto& cd = pb.cands[ci];
            double lexical = 0.0;
            lexical += std::max({ scoreFeatureOverlap(ctxFeat, cd.headFeat, 1.0),
                                  scoreFeatureOverlap(ctxFeat, cd.tailFeat, 0.82),
                                  scoreFeatureOverlap(ctxFeat, cd.childFeat, 0.45) });
            lexical += std::max({ scoreFeatureOverlap(trFeat, cd.headFeat, 0.55),
                                  scoreFeatureOverlap(trFeat, cd.tailFeat, 0.45),
                                  scoreFeatureOverlap(trFeat, cd.childFeat, 0.30) });
            lexical += std::max({ scoreFeatureOverlap(decFeat, cd.headFeat, 1.25),
                                  scoreFeatureOverlap(decFeat, cd.tailFeat, 1.0),
                                  scoreFeatureOverlap(decFeat, cd.childFeat, 0.50) });
            const double total = lexical + computePosAdj(cd);
            if (total > bestScore) {
                bestScore = total;
                bestLexical = lexical;
                bestIdx = static_cast<int>(ci);
            }
        }

        bool uniqueDecisionPosMatch = false;
        if (ai.matchedSenseIdx >= 0 && bestIdx >= 0 && !effectivePosFam.empty() &&
            pb.cands[static_cast<size_t>(bestIdx)].posFam == effectivePosFam) {
            int samePosCount = 0;
            for (const auto& cd : pb.cands) {
                if (cd.posFam == effectivePosFam) ++samePosCount;
            }
            uniqueDecisionPosMatch = (samePosCount == 1);
        }

        if (bestIdx >= 0 && ((bestLexical >= 1.35 && bestScore >= 2.2) || uniqueDecisionPosMatch)) {
            pb.winnerIdx = bestIdx;
            const auto& win = pb.cands[static_cast<size_t>(bestIdx)];
            mergeFeaturesInto(bridgedFeat, win.headFeat);
            mergeFeaturesInto(bridgedFeat, win.tailFeat);
            mergeFeaturesInto(bridgedFeat, win.childFeat);
            hasBridge = true;
        }
    }

    // Pass 2: Cross-lingual / monolingual dictionary blocks (e.g. Oxford Dictionary of English, NOAD, Thesaurus
    // when AI targetLanguage is Chinese/Japanese/Turkish/etc.) — resolve via bridged sibling features + sentence cues.
    if (hasBridge || !sentCtxFeat.wordStems.empty() || !sentCtxFeat.cjkChars.empty()) {
        for (auto& pb : prepared) {
            if (pb.winnerIdx >= 0) continue;
            int bestIdx = -1;
            double bestScore = -1e9;
            double bestLexical = 0.0;
            for (size_t ci = 0; ci < pb.cands.size(); ++ci) {
                const auto& cd = pb.cands[ci];
                double lexical = 0.0;
                if (hasBridge) {
                    lexical += std::max({ scoreFeatureOverlap(bridgedFeat, cd.headFeat, 0.92),
                                          scoreFeatureOverlap(bridgedFeat, cd.tailFeat, 0.78),
                                          scoreFeatureOverlap(bridgedFeat, cd.childFeat, 0.48) });
                }
                lexical += std::max({ scoreFeatureOverlap(sentCtxFeat, cd.headFeat, 0.68),
                                      scoreFeatureOverlap(sentCtxFeat, cd.tailFeat, 0.58),
                                      scoreFeatureOverlap(sentCtxFeat, cd.childFeat, 0.52) });
                const double total = lexical + computePosAdj(cd);
                if (total > bestScore) {
                    bestScore = total;
                    bestLexical = lexical;
                    bestIdx = static_cast<int>(ci);
                }
            }
            if (bestIdx >= 0 && bestLexical >= 1.25 && bestScore >= 2.1) {
                pb.winnerIdx = bestIdx;
            }
        }
    }

    // Apply resolved sense matches to each block's collapsed reel & active line index
    for (const auto& pb : prepared) {
        if (pb.winnerIdx < 0) continue;
        auto& vb = model.blocks[pb.modelBlockIdx];
        const auto& winner = pb.cands[static_cast<size_t>(pb.winnerIdx)];
        if (vb.expanded || !vb.canExpand) {
            if (winner.fullIdx < vb.lines.size()) {
                vb.matchedLineIdx = static_cast<int>(winner.fullIdx);
            }
        } else {
            if (winner.reelIdx < vb.reelLines.size()) {
                vb.matchedReelIdx = static_cast<int>(winner.reelIdx);
            }
            if (winner.reelIdx < vb.lines.size()) {
                vb.matchedLineIdx = static_cast<int>(winner.reelIdx);
            }
        }
    }
}

} // namespace ui
} // namespace hoverdict
