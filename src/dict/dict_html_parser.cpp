#include "dict/dict_html_parser.h"
#include "dict/dict_html_dom.h"

#include "common/utf8.h"
#include "dict/hdict_reader.h"
#include "dict/phonetic_utils.h"

#include <algorithm>
#include <vector>

namespace hoverdict {

namespace {

using namespace dict_html;

// Structured extraction for open-learner-dict & semantic class-marked MDX entries (.od-sec / .od-pg / .od-s / .od-infl).
bool tryExtractSemanticStructuredMdx(const std::vector<HtmlNode>& arena,
                                     const std::string& queriedKey,
                                     const std::string& indexHeadword,
                                     const std::string& dictTitle,
                                     const std::string& accent,
                                     DictEntry& outEntry) {
    std::vector<int> secNodes;
    auto findSections = [&](auto& self, int idx) -> void {
        const auto& nd = arena[static_cast<size_t>(idx)];
        if (nd.tag == "section" || nd.hasClass("od-sec")) {
            secNodes.push_back(idx);
            return;
        }
        for (int c : nd.children) self(self, c);
    };
    findSections(findSections, 0);
    if (secNodes.empty()) return false;

    std::string primaryHw;
    std::string primaryIpa;
    std::vector<std::string> headerTags;
    std::vector<std::string> inflectionLemmas;
    std::vector<DictRichSection> richSections;
    std::vector<DictSense> conciseSenses;
    bool hasLexicalSenses = false;

    auto addHeaderTag = [&](const std::string& t) {
        std::string clean = trimAscii(t);
        if (clean.empty()) return;
        if (clean == "\xE5\x9B\x9B\xE7\xBA\xA7") clean = "CET4";
        else if (clean == "\xE5\x85\xAD\xE7\xBA\xA7") clean = "CET6";
        if (std::find(headerTags.begin(), headerTags.end(), clean) == headerTags.end()) {
            headerTags.push_back(std::move(clean));
        }
    };

    for (size_t si = 0; si < secNodes.size(); ++si) {
        const int secIdx = secNodes[si];
        const auto& secNode = arena[static_cast<size_t>(secIdx)];

        int inflUlIdx = -1;
        for (int c : secNode.children) {
            if (arena[static_cast<size_t>(c)].hasClass("od-infl")) { inflUlIdx = c; break; }
        }
        if (inflUlIdx >= 0) {
            std::vector<std::string> inflLines;
            for (int li : arena[static_cast<size_t>(inflUlIdx)].children) {
                const auto& liNode = arena[static_cast<size_t>(li)];
                if (liNode.tag != "li") continue;
                std::string lemmaWord, inflType;
                for (int sub : liNode.children) {
                    const auto& sn = arena[static_cast<size_t>(sub)];
                    if (sn.hasClass("od-iw")) {
                        lemmaWord = trimAscii(collectCleanInlineText(arena, sub));
                        if (lemmaWord.empty() && !sn.href.empty()) lemmaWord = extractEntryLinkTarget(sn.href);
                    } else if (sn.hasClass("od-it")) {
                        inflType = trimAscii(collectCleanInlineText(arena, sub));
                    }
                }
                if (!lemmaWord.empty()) {
                    if (std::find(inflectionLemmas.begin(), inflectionLemmas.end(), lemmaWord) == inflectionLemmas.end()) {
                        inflectionLemmas.push_back(lemmaWord);
                    }
                    std::string line = "\xE2\x80\xA2 " + lemmaWord;
                    if (!inflType.empty()) line += " (" + inflType + ")";
                    inflLines.push_back(std::move(line));
                }
            }
            if (!inflLines.empty()) {
                DictRichSection infSec;
                if (hasLexicalSenses) {
                    infSec.heading = "\xE8\xAF\x8D\xE5\xBD\xA2\xE8\xBF\x98\xE5\x8E\x9F"; // 词形还原
                    infSec.isAppendix = true;
                }
                infSec.lines = std::move(inflLines);
                richSections.push_back(std::move(infSec));
            }
            continue;
        }

        std::string secHw;
        std::string secIpa;
        std::vector<std::string> metaNotes;
        std::vector<DictRichSection> secAppendices;

        for (int c : secNode.children) {
            const auto& cn = arena[static_cast<size_t>(c)];

            if (cn.hasClass("od-hd") || cn.tag == "h1" || cn.tag == "h2") {
                auto findHw = [&](auto& self, int nIdx) -> std::string {
                    const auto& n = arena[static_cast<size_t>(nIdx)];
                    if (n.hasClass("od-hw") || n.tag == "h1" || n.tag == "h2") {
                        return trimAscii(collectCleanInlineText(arena, nIdx));
                    }
                    for (int ch : n.children) {
                        std::string r = self(self, ch);
                        if (!r.empty()) return r;
                    }
                    return {};
                };
                secHw = findHw(findHw, c);
                if (!secHw.empty()) {
                    if (primaryHw.empty() ||
                        toLowerUtf8(secHw, false) == toLowerUtf8(queriedKey, false)) {
                        primaryHw = secHw;
                    }
                }
                continue;
            }

            if (cn.hasClass("od-meta")) {
                for (int bIdx : cn.children) {
                    const auto& bn = arena[static_cast<size_t>(bIdx)];
                    if (bn.isText()) continue;
                    std::string bTxt = trimAscii(collectCleanInlineText(arena, bIdx));
                    if (bTxt.empty()) continue;
                    if (bn.hasClass("warn")) {
                        if (si == 0 && bTxt != "\xE4\xBB\x85\xE4\xBE\x9B\xE5\x8F\x82\xE8\x80\x83") {
                            metaNotes.push_back("(" + bTxt + ")");
                        }
                    } else if (si == 0 && bTxt != "\xE7\xAE\x80\xE9\x87\x8A") {
                        addHeaderTag(bTxt);
                    }
                }
                continue;
            }

            if (cn.hasClass("od-ipa")) {
                secIpa = extractAccentIpaFromNode(arena, c, accent);
                if (!secIpa.empty() && primaryIpa.empty()) primaryIpa = secIpa;
                continue;
            }

            if (cn.hasClass("od-bar")) {
                std::string barTxt = trimAscii(collectCleanInlineText(arena, c));
                if (!barTxt.empty()) metaNotes.push_back("(" + barTxt + ")");
                continue;
            }

            if (cn.hasClass("od-nm")) {
                DictRichSection nmSec;
                for (int li : cn.children) {
                    const auto& ln = arena[static_cast<size_t>(li)];
                    if (ln.tag != "li") continue;
                    std::string typeBadge, zhName, noteTxt;
                    for (int sub : ln.children) {
                        const auto& sn = arena[static_cast<size_t>(sub)];
                        if (sn.hasClass("od-b")) typeBadge = trimAscii(collectCleanInlineText(arena, sub));
                        else if (sn.hasClass("od-zh")) zhName = trimAscii(collectCleanInlineText(arena, sub));
                        else if (sn.hasClass("od-note")) noteTxt = trimAscii(collectCleanInlineText(arena, sub));
                    }
                    if (zhName.empty()) zhName = trimAscii(collectCleanInlineText(arena, li));
                    if (zhName.empty()) continue;
                    std::string line;
                    if (!typeBadge.empty()) line += "[" + typeBadge + "] ";
                    line += zhName;
                    if (!noteTxt.empty()) line += " \xE2\x80\x94 " + noteTxt;
                    nmSec.lines.push_back(line);
                    if (conciseSenses.size() < 6) conciseSenses.push_back({ "", line, "" });
                    hasLexicalSenses = true;
                }
                if (!nmSec.lines.empty()) richSections.push_back(std::move(nmSec));
                continue;
            }

            if (cn.hasClass("od-pg")) {
                std::string posAbbr;
                std::string groupIpa;
                int olIdx = -1;
                int directZhIdx = -1;
                for (int sub : cn.children) {
                    const auto& sn = arena[static_cast<size_t>(sub)];
                    if (sn.hasClass("od-phdr")) {
                        for (int hc : sn.children) {
                            const auto& hn = arena[static_cast<size_t>(hc)];
                            if (hn.hasClass("od-pos")) posAbbr = normalizeStandardPosBadge(collectCleanInlineText(arena, hc));
                            else if (hn.hasClass("od-pipa")) groupIpa = extractAccentIpaFromNode(arena, hc, accent);
                        }
                    } else if (sn.tag == "ol" || sn.tag == "ul" || sn.hasClass("od-sl")) {
                        olIdx = sub;
                    } else if (sn.hasClass("od-zh")) {
                        directZhIdx = sub;
                    }
                }
                if (!groupIpa.empty() && primaryIpa.empty()) primaryIpa = groupIpa;

                DictRichSection posSec;
                posSec.heading = posAbbr;
                const bool showHeteronymGroupIpa = !groupIpa.empty() && !primaryIpa.empty() && groupIpa != primaryIpa;

                if (olIdx >= 0) {
                    const auto& olNode = arena[static_cast<size_t>(olIdx)];
                    std::vector<int> senseLis;
                    for (int li : olNode.children) {
                        if (arena[static_cast<size_t>(li)].tag == "li") senseLis.push_back(li);
                    }
                    const bool numberSenses = (senseLis.size() >= 2);
                    for (size_t sIdx = 0; sIdx < senseLis.size(); ++sIdx) {
                        const auto& liNode = arena[static_cast<size_t>(senseLis[sIdx])];
                        int sbIdx = senseLis[sIdx];
                        for (int sub : liNode.children) {
                            if (arena[static_cast<size_t>(sub)].hasClass("od-sb")) { sbIdx = sub; break; }
                        }

                        std::string zhDef, enDef, senseIpa;
                        std::vector<std::string> subLines;
                        for (int sub : arena[static_cast<size_t>(sbIdx)].children) {
                            const auto& sn = arena[static_cast<size_t>(sub)];
                            if (sn.hasClass("od-zh")) {
                                std::string gram, regs, zht;
                                for (int zc : sn.children) {
                                    const auto& zn = arena[static_cast<size_t>(zc)];
                                    if (zn.hasClass("od-gram")) gram = trimAscii(collectCleanInlineText(arena, zc));
                                    else if (zn.hasClass("od-reg")) {
                                        std::string r = trimAscii(collectCleanInlineText(arena, zc));
                                        if (!r.empty()) {
                                            if (!regs.empty()) regs += " ";
                                            regs += "[" + r + "]";
                                        }
                                    } else if (zn.hasClass("od-zht")) {
                                        zht = trimAscii(collectCleanInlineText(arena, zc));
                                    }
                                }
                                if (zht.empty()) zht = trimAscii(collectCleanInlineText(arena, sub));
                                if (!gram.empty()) zhDef += gram + " ";
                                if (!regs.empty()) zhDef += regs + " ";
                                zhDef += zht;
                                zhDef = trimAscii(zhDef);
                            } else if (sn.hasClass("od-en")) {
                                enDef = trimAscii(collectCleanInlineText(arena, sub));
                            } else if (sn.hasClass("od-sipa")) {
                                senseIpa = extractAccentIpaFromNode(arena, sub, accent);
                                if (!senseIpa.empty() && primaryIpa.empty()) primaryIpa = senseIpa;
                            } else if (sn.hasClass("od-pats")) {
                                std::vector<std::string> pats;
                                for (int pc : sn.children) {
                                    if (arena[static_cast<size_t>(pc)].isText()) continue;
                                    std::string pt = trimAscii(collectCleanInlineText(arena, pc));
                                    if (!pt.empty()) pats.push_back(std::move(pt));
                                }
                                if (!pats.empty()) {
                                    std::string joined = "\xE2\x80\xA2 \xE6\x90\xAD\xE9\x85\x8D: "; // • 搭配:
                                    for (size_t pi = 0; pi < pats.size(); ++pi) {
                                        if (pi > 0) joined += ",  ";
                                        joined += pats[pi];
                                    }
                                    subLines.push_back(std::move(joined));
                                }
                            } else if (sn.hasClass("od-exs")) {
                                for (int exc : sn.children) {
                                    const auto& exn = arena[static_cast<size_t>(exc)];
                                    if (exn.isText()) continue;
                                    std::string exe, exz;
                                    for (int ec : exn.children) {
                                        const auto& en = arena[static_cast<size_t>(ec)];
                                        if (en.hasClass("od-exe")) exe = trimAscii(collectCleanInlineText(arena, ec));
                                        else if (en.hasClass("od-exz")) exz = trimAscii(collectCleanInlineText(arena, ec));
                                    }
                                    if (!exe.empty() || !exz.empty()) {
                                        std::string exLine = "\xE2\x96\xB8 ";
                                        if (!exe.empty() && !exz.empty()) exLine += exe + "  " + exz;
                                        else exLine += (!exe.empty() ? exe : exz);
                                        subLines.push_back(std::move(exLine));
                                    }
                                }
                            } else if (sn.hasClass("od-rel")) {
                                std::string rk;
                                std::vector<std::string> words;
                                for (int rc : sn.children) {
                                    const auto& rn = arena[static_cast<size_t>(rc)];
                                    if (rn.isText()) continue;
                                    if (rn.hasClass("od-rk")) rk = trimAscii(collectCleanInlineText(arena, rc));
                                    else {
                                        std::string w = trimAscii(collectCleanInlineText(arena, rc));
                                        if (!w.empty()) words.push_back(std::move(w));
                                    }
                                }
                                if (!words.empty()) {
                                    std::string relLine = "\xE2\x80\xA2 ";
                                    if (!rk.empty()) relLine += rk + ": ";
                                    for (size_t wi = 0; wi < words.size(); ++wi) {
                                        if (wi > 0) relLine += ", ";
                                        relLine += words[wi];
                                    }
                                    subLines.push_back(std::move(relLine));
                                }
                            }
                        }

                        if (!zhDef.empty() || !enDef.empty()) {
                            std::string defLine;
                            if (si > 0 && sIdx == 0 && !secHw.empty() &&
                                toLowerUtf8(secHw, false) != toLowerUtf8(primaryHw, false)) {
                                defLine += secHw + " \xE2\x80\x94 ";
                            }
                            if (numberSenses) defLine += std::to_string(sIdx + 1) + ". ";
                            if (sIdx == 0 && showHeteronymGroupIpa) {
                                defLine += "/" + groupIpa + "/ ";
                            } else if (!senseIpa.empty() && senseIpa != primaryIpa) {
                                defLine += "/" + senseIpa + "/ ";
                            }
                            if (!zhDef.empty() && !enDef.empty()) {
                                defLine += zhDef + "  \xC2\xB7  " + enDef;
                            } else {
                                defLine += !zhDef.empty() ? zhDef : enDef;
                            }
                            posSec.lines.push_back(defLine);
                            for (auto& sl : subLines) posSec.lines.push_back(std::move(sl));

                            if (conciseSenses.size() < 10) {
                                conciseSenses.push_back({ posAbbr, !zhDef.empty() ? zhDef : enDef, enDef });
                            }
                            hasLexicalSenses = true;
                        }
                    }
                } else if (directZhIdx >= 0) {
                    std::string zh = trimAscii(collectCleanInlineText(arena, directZhIdx));
                    if (!zh.empty()) {
                        posSec.lines.push_back(zh);
                        if (conciseSenses.size() < 10) conciseSenses.push_back({ posAbbr, zh, "" });
                        hasLexicalSenses = true;
                    }
                }

                if (!posSec.lines.empty()) {
                    richSections.push_back(std::move(posSec));
                }
                continue;
            }

            if (cn.tag == "aside" || cn.hasClass("od-usage-note")) {
                std::string title, body;
                for (int sub : cn.children) {
                    const auto& sn = arena[static_cast<size_t>(sub)];
                    if (sn.hasClass("od-usage-title") || sn.tag == "strong") {
                        title = trimAscii(collectCleanInlineText(arena, sub));
                    } else {
                        std::string piece = trimAscii(collectCleanInlineText(arena, sub));
                        if (!piece.empty()) {
                            if (!body.empty()) body += " ";
                            body += piece;
                        }
                    }
                }
                if (body.empty()) body = trimAscii(collectCleanInlineText(arena, c));
                if (!body.empty()) {
                    DictRichSection noteSec;
                    noteSec.heading = title.empty() ? "USAGE" : title;
                    noteSec.isAppendix = true;
                    noteSec.lines.push_back("\xE2\x80\xA2 " + body);
                    secAppendices.push_back(std::move(noteSec));
                }
                continue;
            }

            if (cn.hasClass("od-ext")) {
                std::string title;
                std::vector<std::string> chips;
                for (int sub : cn.children) {
                    const auto& sn = arena[static_cast<size_t>(sub)];
                    if (sn.hasClass("od-et")) {
                        title = trimAscii(collectCleanInlineText(arena, sub));
                    } else if (sn.hasClass("od-chips")) {
                        for (int ch : sn.children) {
                            if (arena[static_cast<size_t>(ch)].isText()) continue;
                            std::string w = trimAscii(collectCleanInlineText(arena, ch));
                            if (!w.empty()) chips.push_back(std::move(w));
                        }
                    }
                }
                if (!chips.empty()) {
                    std::string line = "\xE2\x80\xA2 ";
                    for (size_t wi = 0; wi < chips.size(); ++wi) {
                        if (wi > 0) line += ",  ";
                        line += chips[wi];
                    }
                    DictRichSection extSec;
                    extSec.heading = title.empty() ? "DERIVATIVES" : title;
                    extSec.isAppendix = true;
                    extSec.lines.push_back(std::move(line));
                    secAppendices.push_back(std::move(extSec));
                }
                continue;
            }

            if (cn.tag == "details" || cn.hasClass("od-fold")) {
                std::string title;
                std::vector<std::string> items;
                for (int sub : cn.children) {
                    const auto& sn = arena[static_cast<size_t>(sub)];
                    if (sn.tag == "summary") {
                        title = trimAscii(collectCleanInlineText(arena, sub));
                        // Strip accordion item-count suffix like "常用搭配 (8)" -> "常用搭配"
                        if (title.size() > 4 && title.back() == ')') {
                            size_t lp = title.rfind(" (");
                            if (lp != std::string::npos && lp > 0) {
                                bool allDigits = (lp + 2 < title.size() - 1);
                                for (size_t di = lp + 2; di + 1 < title.size(); ++di) {
                                    if (title[di] < '0' || title[di] > '9') { allDigits = false; break; }
                                }
                                if (allDigits) title = trimAscii(title.substr(0, lp));
                            }
                        }
                    } else if (sn.tag == "ul" || sn.tag == "ol") {
                        for (int li : sn.children) {
                            const auto& ln = arena[static_cast<size_t>(li)];
                            if (ln.tag != "li") continue;
                            std::string fw, badge, fz;
                            for (int lc : ln.children) {
                                const auto& lcn = arena[static_cast<size_t>(lc)];
                                if (lcn.hasClass("od-fw")) fw = trimAscii(collectCleanInlineText(arena, lc));
                                else if (lcn.hasClass("od-b")) badge = trimAscii(collectCleanInlineText(arena, lc));
                                else if (lcn.hasClass("od-fz")) fz = trimAscii(collectCleanInlineText(arena, lc));
                            }
                            std::string item = "\xE2\x80\xA2 ";
                            if (!fw.empty()) {
                                item += fw;
                                if (!badge.empty() && badge.find('+') == std::string::npos) item += " [" + badge + "]";
                                if (!fz.empty()) item += " \xE2\x80\x94 " + fz;
                            } else {
                                item += trimAscii(collectCleanInlineText(arena, li));
                            }
                            if (item.size() > 4) items.push_back(std::move(item));
                        }
                    }
                }
                if (!items.empty()) {
                    DictRichSection foldSec;
                    foldSec.heading = title.empty() ? "PHRASES" : title;
                    foldSec.isAppendix = true;
                    foldSec.lines = std::move(items);
                    secAppendices.push_back(std::move(foldSec));
                }
                continue;
            }
        }

        for (auto& mn : metaNotes) {
            DictRichSection ms;
            ms.lines.push_back(std::move(mn));
            richSections.push_back(std::move(ms));
        }
        for (auto& ap : secAppendices) {
            richSections.push_back(std::move(ap));
        }
    }

    if (richSections.empty()) return false;

    outEntry = DictEntry{};
    outEntry.found = true;
    outEntry.headword = !primaryHw.empty() ? primaryHw : (!indexHeadword.empty() ? indexHeadword : queriedKey);
    outEntry.source = dictTitle;
    if (!primaryIpa.empty()) {
        outEntry.phonetic = normalizePhoneticForWord(outEntry.headword, primaryIpa);
    }

    if (!headerTags.empty()) {
        std::string tagStr;
        for (size_t i = 0; i < headerTags.size() && i < 3; ++i) {
            if (!tagStr.empty()) tagStr += " \xC2\xB7 ";
            tagStr += headerTags[i];
        }
        outEntry.tags = std::move(tagStr);
    }

    if (!inflectionLemmas.empty()) {
        const std::string lowHw = toLowerUtf8(outEntry.headword, false);
        for (const auto& lem : inflectionLemmas) {
            if (toLowerUtf8(lem, false) != lowHw) {
                outEntry.lemma = lem;
                break;
            }
        }
    }

    if (!hasLexicalSenses && inflectionLemmas.size() >= 2) {
        for (const auto& sec : richSections) {
            for (const auto& ln : sec.lines) conciseSenses.push_back({ "", ln, "" });
        }
    }
    outEntry.senses = conciseSenses;

    DictSourceBlock blk;
    blk.source = dictTitle;
    blk.headword = outEntry.headword;
    blk.phonetic = outEntry.phonetic;
    blk.tags = outEntry.tags;
    blk.senses = outEntry.senses;
    blk.fullSections = std::move(richSections);
    outEntry.dictBlocks.push_back(std::move(blk));
    return true;
}

// Generic DOM-based HTML & XDXF extractor for arbitrary 3rd-party MDX and StarDict HTML/XDXF dictionaries.
bool extractGenericRichHtmlOrXdxf(const std::vector<HtmlNode>& arena,
                                  const std::string& queriedKey,
                                  const std::string& indexHeadword,
                                  const std::string& dictTitle,
                                  const std::string& accent,
                                  DictEntry& outEntry) {
    std::string casedHw;
    std::string extractedIpa;
    std::string redirectLemma;
    std::vector<DictRichSection> sections;
    std::vector<std::string> curLines;
    std::string curPos;

    auto flushCurSection = [&]() {
        if (curLines.empty()) return;
        DictRichSection sec;
        sec.heading = curPos;
        sec.lines = std::move(curLines);
        sections.push_back(std::move(sec));
        curLines.clear();
        curPos.clear();
    };

    const std::string lowQuery = toLowerUtf8(!indexHeadword.empty() ? indexHeadword : queriedKey, false);

    auto walk = [&](auto& self, int idx) -> void {
        const auto& nd = arena[static_cast<size_t>(idx)];
        if (nd.isText()) return;

        if (nd.tag == "k" || nd.tag == "h1" || nd.tag == "h2" ||
            nd.hasClass("headword") || nd.hasClass("hw") || nd.hasClass("hwd")) {
            std::string h = trimAscii(collectCleanInlineText(arena, idx));
            if (!h.empty() && casedHw.empty()) {
                casedHw = h;
                if (toLowerUtf8(h, false) == lowQuery) return;
            }
        }

        if (nd.tag == "tr" ||
            nd.hasClass("ipa") || nd.hasClass("phon") || nd.hasClass("pron") || nd.hasClass("phonetics")) {
            bool isTableRow = false;
            if (nd.tag == "tr") {
                for (int c : nd.children) {
                    const std::string& ct = arena[static_cast<size_t>(c)].tag;
                    if (ct == "td" || ct == "th") { isTableRow = true; break; }
                }
            }
            if (!isTableRow) {
                std::string ph = extractAccentIpaFromNode(arena, idx, accent);
                if (!ph.empty() && ph.size() <= 80) {
                    if (extractedIpa.empty()) extractedIpa = ph;
                    return;
                }
            }
        }

        if (nd.tag == "pos" || nd.tag == "gr" || nd.hasClass("pos")) {
            std::string normPos = normalizeStandardPosBadge(collectCleanInlineText(arena, idx));
            if (!normPos.empty()) {
                if (!curLines.empty() && curPos != normPos) flushCurSection();
                curPos = normPos;
                return;
            }
        }

        if (nd.tag == "details") {
            flushCurSection();
            std::string sumTitle;
            std::vector<std::string> items;
            for (int c : nd.children) {
                const auto& cn = arena[static_cast<size_t>(c)];
                if (cn.tag == "summary") sumTitle = trimAscii(collectCleanInlineText(arena, c));
                else {
                    std::string t = trimAscii(collectCleanInlineText(arena, c));
                    if (!t.empty()) items.push_back("\xE2\x80\xA2 " + t);
                }
            }
            if (!items.empty()) {
                DictRichSection ap;
                ap.heading = sumTitle.empty() ? "NOTES" : sumTitle;
                ap.isAppendix = true;
                ap.lines = std::move(items);
                sections.push_back(std::move(ap));
            }
            return;
        }

        if (nd.tag == "blockquote" || nd.tag == "ex" ||
            nd.hasClass("ex") || nd.hasClass("example")) {
            std::string exTxt = trimAscii(collectCleanInlineText(arena, idx));
            if (!exTxt.empty()) {
                if (exTxt.rfind("\xE2\x96\xB8", 0) != 0) exTxt = "\xE2\x96\xB8 " + exTxt;
                curLines.push_back(std::move(exTxt));
            }
            return;
        }

        if (nd.tag == "a" && redirectLemma.empty() && !nd.href.empty()) {
            std::string t = extractEntryLinkTarget(nd.href);
            if (!t.empty() && toLowerUtf8(t, false) != lowQuery) redirectLemma = std::move(t);
        }

        bool hasChildBlocks = false;
        for (int c : nd.children) {
            const auto& cn = arena[static_cast<size_t>(c)];
            if (!cn.isText() && (isBlockHtmlTag(cn.tag) || cn.tag == "k" || cn.tag == "pos" || cn.tag == "gr" ||
                                 cn.hasClass("headword") || cn.hasClass("hw") || cn.hasClass("ipa") ||
                                 cn.hasClass("phon") || cn.hasClass("pos") || cn.hasClass("ex") || cn.hasClass("example"))) {
                hasChildBlocks = true;
                break;
            }
        }

        if (!hasChildBlocks && idx != 0 && isBlockHtmlTag(nd.tag)) {
            std::string txt = collectCleanInlineText(arena, idx);
            size_t start = 0;
            while (start < txt.size()) {
                size_t nl = txt.find('\n', start);
                if (nl == std::string::npos) nl = txt.size();
                std::string ln = trimAscii(txt.substr(start, nl - start));
                start = nl + 1;
                if (ln.empty()) continue;
                if (curLines.empty() && sections.empty() && toLowerUtf8(ln, false) == lowQuery) {
                    if (casedHw.empty()) casedHw = ln;
                    continue;
                }
                std::vector<DictSense> parsed = parseEcdictSenses(ln, "");
                if (!parsed.empty() && !parsed[0].pos.empty() && !parsed[0].zh.empty()) {
                    std::string normP = normalizeStandardPosBadge(parsed[0].pos);
                    if (!curLines.empty() && curPos != normP) flushCurSection();
                    curPos = normP;
                    curLines.push_back(parsed[0].zh);
                } else {
                    curLines.push_back(std::move(ln));
                }
            }
            return;
        }

        std::string inlineBuf;
        bool prevElem = false;
        auto flushInlineBuf = [&]() {
            if (inlineBuf.empty()) return;
            std::string clean = collapseSpacesUtf8(inlineBuf, false);
            inlineBuf.clear();
            prevElem = false;
            size_t start = 0;
            while (start < clean.size()) {
                size_t nl = clean.find('\n', start);
                if (nl == std::string::npos) nl = clean.size();
                std::string ln = trimAscii(clean.substr(start, nl - start));
                start = nl + 1;
                if (ln.empty()) continue;
                if (curLines.empty() && sections.empty() && toLowerUtf8(ln, false) == lowQuery) {
                    if (casedHw.empty()) casedHw = ln;
                    continue;
                }
                std::vector<DictSense> parsed = parseEcdictSenses(ln, "");
                if (!parsed.empty() && !parsed[0].pos.empty() && !parsed[0].zh.empty()) {
                    std::string normP = normalizeStandardPosBadge(parsed[0].pos);
                    if (!curLines.empty() && curPos != normP) flushCurSection();
                    curPos = normP;
                    curLines.push_back(parsed[0].zh);
                } else {
                    curLines.push_back(std::move(ln));
                }
            }
        };

        for (int c : nd.children) {
            const auto& cn = arena[static_cast<size_t>(c)];
            if (cn.isText()) {
                inlineBuf += cn.text;
                prevElem = false;
            } else if (isBlockHtmlTag(cn.tag) || cn.tag == "k" || cn.tag == "pos" || cn.tag == "gr" ||
                       cn.hasClass("headword") || cn.hasClass("hw") || cn.hasClass("ipa") ||
                       cn.hasClass("phon") || cn.hasClass("pos") || cn.hasClass("ex") || cn.hasClass("example")) {
                flushInlineBuf();
                self(self, c);
            } else {
                if (cn.tag == "a" && redirectLemma.empty() && !cn.href.empty()) {
                    std::string t = extractEntryLinkTarget(cn.href);
                    if (!t.empty() && toLowerUtf8(t, false) != lowQuery) redirectLemma = std::move(t);
                }
                std::string piece = collectCleanInlineText(arena, c);
                if (!piece.empty()) {
                    if (prevElem && needsSiblingElementSpace(inlineBuf, piece)) inlineBuf.push_back(' ');
                    inlineBuf += piece;
                    prevElem = true;
                }
            }
        }
        flushInlineBuf();
    };

    walk(walk, 0);
    flushCurSection();

    if (sections.empty()) return false;

    outEntry = DictEntry{};
    outEntry.found = true;
    outEntry.headword = !casedHw.empty() ? casedHw : (!indexHeadword.empty() ? indexHeadword : queriedKey);
    outEntry.source = dictTitle;
    if (!extractedIpa.empty()) {
        outEntry.phonetic = normalizePhoneticForWord(outEntry.headword, extractedIpa);
    }

    for (const auto& sec : sections) {
        if (sec.isAppendix) continue;
        for (const auto& ln : sec.lines) {
            if (ln.rfind("\xE2\x96\xB8 ", 0) == 0 || ln.rfind("\xE2\x80\xA2 ", 0) == 0) continue;
            if (outEntry.senses.size() < 10) {
                outEntry.senses.push_back({ sec.heading, ln, "" });
            }
        }
    }
    if (outEntry.senses.empty() && !sections[0].lines.empty()) {
        outEntry.senses.push_back({ sections[0].heading, sections[0].lines[0], "" });
    }
    if (isPureInflectionStubEntry(outEntry) && !redirectLemma.empty()) {
        outEntry.lemma = redirectLemma;
    }

    DictSourceBlock blk;
    blk.source = dictTitle;
    blk.headword = outEntry.headword;
    blk.phonetic = outEntry.phonetic;
    blk.senses = outEntry.senses;
    blk.fullSections = std::move(sections);
    outEntry.dictBlocks.push_back(std::move(blk));
    return true;
}

} // namespace

bool parseRichDictHtml(const std::string& queriedKey,
                       const std::string& indexHeadword,
                       const std::string& dictTitle,
                       const std::string& rawMarkup,
                       const std::string& accent,
                       DictEntry& outEntry) {
    if (trimAscii(rawMarkup).empty()) return false;

    if (rawMarkup.find('<') == std::string::npos) {
        std::string plain = trimAscii(decodeHtmlEntitiesUtf8(rawMarkup));
        if (plain.empty()) return false;
        outEntry = DictEntry{};
        outEntry.found = true;
        outEntry.headword = !indexHeadword.empty() ? indexHeadword : queriedKey;
        outEntry.source = dictTitle;
        outEntry.senses = parseEcdictSenses(plain, "");
        if (outEntry.senses.empty()) outEntry.rawFallback = plain;
        return true;
    }

    const auto hiddenClasses = scanInlineHiddenClasses(rawMarkup);
    const auto arena = buildHtmlArena(rawMarkup, hiddenClasses);

    if (tryExtractSemanticStructuredMdx(arena, queriedKey, indexHeadword, dictTitle, accent, outEntry)) {
        return true;
    }
    return extractGenericRichHtmlOrXdxf(arena, queriedKey, indexHeadword, dictTitle, accent, outEntry);
}

} // namespace hoverdict
