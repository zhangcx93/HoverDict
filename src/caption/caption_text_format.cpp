#include "caption/caption_text_format.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_translator.h"
#include "common/utf8.h"

#include <algorithm>
#include <unordered_set>
#include <vector>

namespace hoverdict {

namespace {

bool isAsciiAlnumCh(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool hasMarkdownSyntax(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '`' || c == '[') return true;
        if ((c == '*' || c == '_' || c == '~') && i + 1 < s.size() && s[i + 1] == c) return true;
    }
    return false;
}

std::string stripSafeInlineMarkdown(const std::string& in, bool streamingPartial) {
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        // Inline code: `code`
        if (in[i] == '`') {
            const size_t close = in.find('`', i + 1);
            if (close != std::string::npos) {
                out.append(in, i + 1, close - (i + 1));
                i = close + 1;
                continue;
            }
            if (streamingPartial) {
                out.append(in, i + 1, in.size() - (i + 1));
                break;
            }
        }

        // Markdown link: [label](https://...)
        if (in[i] == '[') {
            const size_t rb = in.find(']', i + 1);
            if (rb != std::string::npos && rb + 1 < in.size() && in[rb + 1] == '(') {
                const size_t rp = in.find(')', rb + 2);
                if (rp != std::string::npos) {
                    const std::string url = in.substr(rb + 2, rp - (rb + 2));
                    if (url.find("://") != std::string::npos || url.rfind("www.", 0) == 0 ||
                        url.rfind("mailto:", 0) == 0) {
                        out.append(in, i + 1, rb - (i + 1));
                        i = rp + 1;
                        continue;
                    }
                }
            }
        }

        // Doubled emphasis markers only: **bold**, __bold__, ~~strike~~
        // (Avoids single `*` / `_` which corrupt snake_case identifiers and "C* algebra".)
        if ((in[i] == '*' || in[i] == '_' || in[i] == '~') &&
            i + 1 < in.size() && in[i + 1] == in[i]) {
            const char d = in[i];
            // Never strip `__` inside an identifier like `foo__bar`.
            if (d == '_' && i > 0 && isAsciiAlnumCh(in[i - 1])) {
                out.push_back(in[i++]);
                continue;
            }
            size_t close = i + 2;
            while (close + 1 < in.size()) {
                if (in[close] == d && in[close + 1] == d) break;
                ++close;
            }
            if (close + 1 < in.size() && in[close] == d && in[close + 1] == d) {
                if (d != '_' || close + 2 >= in.size() || !isAsciiAlnumCh(in[close + 2])) {
                    out.append(in, i + 2, close - (i + 2));
                    i = close + 2;
                    continue;
                }
            } else if (streamingPartial) {
                out.append(in, i + 2, in.size() - (i + 2));
                break;
            }
        }

        out.push_back(in[i++]);
    }

    // Suppress dangling single half-marker at end of streaming partial (`*`, `~`) only if preceded by space.
    if (streamingPartial && !out.empty() && (out.back() == '*' || out.back() == '~')) {
        if (out.size() == 1 || out[out.size() - 2] == ' ') {
            out.pop_back();
        }
    }
    return out;
}

} // namespace

std::string normalizeCaptionRichText(const std::string& raw, bool streamingPartial) {
    if (raw.empty()) return {};
    if (!hasMarkdownSyntax(raw)) {
        if (streamingPartial && !raw.empty() && (raw.back() == '*' || raw.back() == '~') &&
            (raw.size() == 1 || raw[raw.size() - 2] == ' ')) {
            return raw.substr(0, raw.size() - 1);
        }
        return raw;
    }
    return stripSafeInlineMarkdown(raw, streamingPartial);
}

namespace {

struct AsrTrapRule {
    std::vector<uint32_t> misLowCps;
    std::string canonical;
    bool leftSpaced = false;
    bool leftHangul = false;
    bool rightSpaced = false;
};

bool isSpacedWordCp(uint32_t cp) {
    if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9') || cp == '_') return true;
    return cp >= 0x80u && isUnicodeLetterCp(cp) && !isCjkIdeographCp(cp) && !isKanaCp(cp) && !isHangulCp(cp);
}

} // namespace

std::string applyGlossaryAsrTrapRepairs(const std::string& text, const std::string& glossary) {
    if (text.empty() || glossary.size() < 7) return text;
    const std::string gLow = toLowerAscii(glossary);
    if (gLow.find("asr:") == std::string::npos && gLow.find("asr\xEF\xBC\x9A") == std::string::npos) return text;

    std::vector<AsrTrapRule> rules;
    for (size_t pos = 0; pos < glossary.size(); ) {
        size_t sep = glossary.find(';', pos);
        if (sep == std::string::npos) sep = glossary.size();
        const std::string item = trimAscii(glossary.substr(pos, sep - pos));
        pos = sep + 1;
        const size_t eq = item.find('=');
        const std::string lhs = (eq == std::string::npos) ? item : trimAscii(item.substr(0, eq));
        const std::string rhs = (eq == std::string::npos || eq + 1 >= item.size()) ? std::string{} : trimAscii(item.substr(eq + 1));
        size_t op = lhs.find('('), opLen = 1;
        if (const size_t fw = lhs.find("\xEF\xBC\x88"); fw != std::string::npos && (op == std::string::npos || fw < op)) {
            op = fw; opLen = 3;
        }
        if (op == std::string::npos) continue;
        size_t cl = lhs.find(')', op + opLen);
        if (const size_t fw = lhs.find("\xEF\xBC\x89", op + opLen); fw != std::string::npos && (cl == std::string::npos || fw < cl)) {
            cl = fw;
        }
        if (cl == std::string::npos || cl <= op + opLen) continue;
        const std::string canon = trimAscii(lhs.substr(0, op));
        const std::string inside = trimAscii(lhs.substr(op + opLen, cl - (op + opLen)));
        const size_t pLen = asciiStartsWithIgnoreCase(inside, "asr:") ? 4u
            : ((inside.size() >= 6u && asciiStartsWithIgnoreCase(inside, "asr") && inside.compare(3, 3, "\xEF\xBC\x9A") == 0) ? 6u : 0u);
        if (canon.empty() || pLen == 0) continue;

        std::string vars;
        for (size_t i = pLen; i < inside.size(); ) {
            if (inside[i] == ',' || inside[i] == '|') { vars.push_back('/'); ++i; }
            else if (i + 3 <= inside.size() && (inside.compare(i, 3, "\xEF\xBC\x8C") == 0 || inside.compare(i, 3, "\xE3\x80\x81") == 0)) {
                vars.push_back('/'); i += 3;
            } else vars.push_back(inside[i++]);
        }
        const ScriptCounts rSc = countScriptsUtf8(rhs), cSc = countScriptsUtf8(canon);
        const std::string canonLow = toLowerUtf8(canon), rhsLow = toLowerUtf8(rhs);
        for (size_t vp = 0; vp < vars.size(); ) {
            size_t vs = vars.find('/', vp);
            if (vs == std::string::npos) vs = vars.size();
            const std::string mis = trimAscii(vars.substr(vp, vs - vp));
            vp = vs + 1;
            bool allAsc = true, hasLet = false;
            std::vector<uint32_t> cps;
            for (size_t mi = 0; mi < mis.size(); ) {
                const uint32_t cp = decodeUtf8Codepoint(mis, mi);
                if (cp >= 0x80u) allAsc = false;
                if (isUnicodeLetterCp(cp)) hasLet = true;
                cps.push_back(toLowerCodepoint(cp));
            }
            if (!hasLet || cps.size() < (allAsc ? 3u : 2u)) continue;
            const std::string mLow = toLowerUtf8(mis);
            if (mLow == canonLow || (!rhsLow.empty() && mLow == rhsLow)) continue;
            if (canonLow.find(mLow) != std::string::npos || (!rhsLow.empty() && rhsLow.find(mLow) != std::string::npos)) continue;
            const ScriptCounts mSc = countScriptsUtf8(mis);
            if (cSc.cjk > 0 && cSc.cjk == cSc.total() && mSc.cjk > 0 && mSc.cjk == mSc.total() && mSc.cjk != cSc.cjk) continue;
            if (!rhs.empty() && ((rSc.cjk && !cSc.cjk && mSc.cjk) || (rSc.kana && !cSc.kana && mSc.kana) ||
                (rSc.hangul && !cSc.hangul && mSc.hangul) || (rSc.cyrillic && !cSc.cyrillic && mSc.cyrillic) ||
                (rSc.arabic && !cSc.arabic && mSc.arabic))) continue;
            const bool leftSp = isSpacedWordCp(cps.front());
            const bool leftHg = isHangulCp(cps.front());
            const bool rightSp = isSpacedWordCp(cps.back());
            rules.push_back(AsrTrapRule{ std::move(cps), canon, leftSp, leftHg, rightSp });
        }
    }
    if (rules.empty()) return text;
    std::sort(rules.begin(), rules.end(), [](const AsrTrapRule& a, const AsrTrapRule& b) {
        return a.misLowCps.size() > b.misLowCps.size();
    });

    std::string out = text;
    struct Span { uint32_t raw, low; size_t b0, b1; };
    for (const auto& r : rules) {
        std::vector<Span> sp;
        for (size_t i = 0; i < out.size(); ) {
            const size_t b0 = i;
            const uint32_t cp = decodeUtf8Codepoint(out, i);
            sp.push_back(Span{ cp, toLowerCodepoint(cp), b0, i });
        }
        const size_t K = r.misLowCps.size();
        if (sp.size() < K) continue;
        std::string reb;
        size_t curB = 0, idx = 0;
        bool hitAny = false;
        while (idx + K <= sp.size()) {
            bool ok = true;
            for (size_t k = 0; k < K; ++k) if (sp[idx + k].low != r.misLowCps[k]) { ok = false; break; }
            const bool lOk = idx == 0 || ((!r.leftSpaced || !isSpacedWordCp(sp[idx - 1].raw)) &&
                                          (!r.leftHangul || !isHangulCp(sp[idx - 1].raw)));
            const bool rOk = (idx + K >= sp.size()) || !r.rightSpaced || !isSpacedWordCp(sp[idx + K].raw);
            if (!ok || !lOk || !rOk) { ++idx; continue; }
            if (!hitAny) { reb.reserve(out.size() + 16); hitAny = true; }
            reb.append(out, curB, sp[idx].b0 - curB);
            std::string rep = r.canonical;
            if (!rep.empty() && rep[0] >= 'a' && rep[0] <= 'z' && sp[idx].raw >= 'A' && sp[idx].raw <= 'Z') {
                rep[0] = static_cast<char>(rep[0] - 'a' + 'A');
            }
            reb += rep;
            curB = sp[idx + K - 1].b1;
            idx += K;
        }
        if (hitAny) { reb.append(out, curB, out.size() - curB); out = std::move(reb); }
    }
    return out;
}

std::string stabilizeFinalAgainstConvergedInterim(const std::string& settledInterim,
                                                  const std::string& finalText,
                                                  uint32_t interimFrames) {
    if (settledInterim.empty() || finalText.empty() || interimFrames < 4u) return finalText;

    const ScriptCounts iSc = countScriptsUtf8(settledInterim);
    const ScriptCounts fSc = countScriptsUtf8(finalText);

    // 1) Guard against pure-CJK converged speech being hallucinatory-translated into Latin on FINAL.
    if (iSc.cjk >= 6u && iSc.cjk * 3u >= iSc.total() * 2u && fSc.cjk == 0u && fSc.latin >= 10u) {
        return sanitizeCaptionTranscript(settledInterim, /*streamingPartial=*/false);
    }

    // 2) Guard against anchored interior CJK syllable collapse on multi-sentence turns
    //    (e.g. 18 frames of "我来西班牙 26 年了" collapsing to "我来西卖26年了", or "一把钥匙。它是一种" -> "一把药。它是一种").
    if (interimFrames < 5u || iSc.cjk < 8u || fSc.cjk < 7u) return finalText;

    struct NonSpaceCp { uint32_t cp; size_t b0, b1; };
    auto extractNonSpace = [](const std::string& s) {
        std::vector<NonSpaceCp> out;
        for (size_t i = 0; i < s.size(); ) {
            const size_t b0 = i;
            const uint32_t cp = decodeUtf8Codepoint(s, i);
            if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n') continue;
            out.push_back(NonSpaceCp{ cp, b0, i });
        }
        return out;
    };
    const auto iTok = extractNonSpace(settledInterim);
    const auto fTok = extractNonSpace(finalText);
    if (iTok.size() <= fTok.size() || fTok.size() < 7u) return finalText;

    size_t pref = 0;
    const size_t maxPref = std::min(iTok.size(), fTok.size());
    while (pref < maxPref && iTok[pref].cp == fTok[pref].cp) ++pref;
    if (pref < 2u || pref + 5u > fTok.size() || pref + 6u > iTok.size()) return finalText;

    for (size_t fGap = 1u; fGap <= 2u && pref + fGap + 4u <= fTok.size(); ++fGap) {
        bool fAllCjk = true;
        for (size_t k = 0; k < fGap; ++k) {
            if (!isCjkIdeographCp(fTok[pref + k].cp)) { fAllCjk = false; break; }
        }
        if (!fAllCjk) break;

        for (size_t iGap = fGap + 1u; iGap <= 3u && pref + iGap + 4u <= iTok.size(); ++iGap) {
            bool iAllCjk = true;
            for (size_t k = 0; k < iGap; ++k) {
                if (!isCjkIdeographCp(iTok[pref + k].cp)) { iAllCjk = false; break; }
            }
            if (!iAllCjk) continue;

            bool rightAnchorOk = true;
            for (size_t a = 0; a < 4u; ++a) {
                if (iTok[pref + iGap + a].cp != fTok[pref + fGap + a].cp) { rightAnchorOk = false; break; }
            }
            if (rightAnchorOk) {
                std::string patched;
                patched.reserve(finalText.size() + 8u);
                patched.append(finalText, 0, fTok[pref].b0);
                patched.append(settledInterim, iTok[pref].b0, iTok[pref + iGap - 1u].b1 - iTok[pref].b0);
                patched.append(finalText, fTok[pref + fGap - 1u].b1, finalText.size() - fTok[pref + fGap - 1u].b1);
                return patched;
            }
        }
    }
    return finalText;
}

std::string buildLocalCaptionLinesSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock) {
    std::string prompt = "Live subtitle segmenter and translator into " + destLang + ".\n"
        "Input: optional <prev> (preceding subtitle line, possibly cut mid-clause) and <speech>.\n"
        "Output JSON: {\"same_lang\": boolean, \"merge_prev\": boolean, \"lines\": [{\"o\": string, \"t\": string}, ...]}.\n"
        "Rules:\n"
        "1. If <speech> ITSELF is already completely in " + destLang + ": set \"same_lang\": true, \"merge_prev\": false, \"lines\": [].\n"
        "2. Set \"merge_prev\": true ONLY when <prev> ends mid-clause AND <speech>'s opening directly completes that exact clause (put combined <prev>+completing clause in lines[0].\"o\" and full translation in lines[0].\"t\"; later units in lines[1..]). Otherwise \"merge_prev\": false and NEVER repeat <prev>.\n"
        "3. Judge line breaks purely from content, grammar, and meaning (fast or jump-cut edited speech often lacks pauses or ASR punctuation between sentences): retrospectively split <speech> into concise readable subtitle lines (1 sentence or self-contained clause per line) wherever subsequent words confirm a clear breakpoint, without splitting mid-clause or at uncertain boundaries. Keep \"o\" verbatim in source language; write natural pure " + destLang + " in \"t\". Fix obvious ASR homophones using <scene>; never invent content from <scene> not spoken in <speech>. Plain text only (no Markdown/LaTeX).\n"
        "Examples:\n"
        "- <speech>First point is clear now let's check the data</speech> -> {\"same_lang\":false,\"merge_prev\":false,\"lines\":[{\"o\":\"First point is clear\",\"t\":\"<" + destLang + " 1>\"},{\"o\":\"now let's check the data\",\"t\":\"<" + destLang + " 2>\"}]}\n"
        "- <prev>Because the cache</prev> + <speech>was cold, latency spiked.</speech> -> {\"same_lang\":false,\"merge_prev\":true,\"lines\":[{\"o\":\"Because the cache was cold, latency spiked.\",\"t\":\"<merged " + destLang + ">\"}]}";
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

std::string buildGeminiLiveDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock) {
    std::string prompt = "Live simultaneous subtitle segmenter and translator to " + destLang + ".\n"
        "Input: optional <ctx>, optional <prev> (immediately preceding line, possibly cut mid-clause), optional Previous speech / Already on screen (temporary draft of the current unsplit row), and Current speech.\n"
        "Judge segmentation and completeness purely from the content, grammar, and meaning of Current speech (fast or jump-cut edited speech often lacks pauses or ASR punctuation between sentences).\n"
        "1) \"merge_prev\": true ONLY when <prev> ended mid-clause AND Current speech's opening directly completes that clause (put FULL merged <prev>+completing clause as completed[0] with FULL " + destLang + " translation). Otherwise false and NEVER repeat <prev>.\n"
        "2) Retrospective split (scan ALL of Current speech left-to-right FIRST, even inside text already covered by Already on screen):\n"
        "   - Split at EVERY boundary where a sentence, speaker turn, or self-contained clause is syntactically/semantically complete AND subsequent words in Current speech already begin the next thought with enough context that the breakpoint is certain and will never need to be undone (1 concise sentence/thought per completed item; never lump multiple completed sentences into one completed item or into live_t).\n"
        "   - Put every confirmed leading unit into \"completed\" ({o: exact verbatim source, t: natural " + destLang + " or \"\" if already " + destLang + "}), and set live_op/live_t for ONLY the final trailing thought after the last confirmed breakpoint (\"replace\"=trailing translation; \"already_target_lang\"=trailing speech already " + destLang + "; \"keep\"=empty tail when completed covers a merged <prev>+Current unit).\n"
        "   - Hold off splitting a boundary if it is still grammatically ambiguous or mid-clause.\n"
        "3) No confirmed internal breakpoint yet (Current speech is still one single subtitle thought, completed is empty & !merge_prev): set live_op/live_t to \"append\" (ONLY new suffix after Already on screen when accurate and still one single thought), \"replace\" (full translation; keep Already on screen's opening wording if accurate), \"keep\" (unchanged), or \"already_target_lang\".\n"
        "4) Natural pure " + destLang + " (omit trailing period on unfinished fragments; punctuate completed thoughts naturally). Fix obvious ASR homophones using <scene>; never echo or invent content from <ctx>/<scene> not grounded in Current speech. Plain text only.";
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

std::string buildGeminiHeliumDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock) {
    std::string prompt = "Live subtitle segmenter & translator to " + destLang + ". Output ONLY tagged lines (no markdown, no JSON, no extra text):\n"
        "Judge segmentation and completeness purely from the content, grammar, and meaning of Current speech (fast or jump-cut edited speech often lacks pauses or ASR punctuation between sentences).\n"
        "Optional line 1: P (ONLY if <prev> was cut mid-clause AND Current speech's opening directly completes that exact clause; first O:/T: MUST cover ALL of <prev>+completing clause; omit P otherwise and NEVER repeat <prev>).\n"
        "1) Retrospective split (scan ALL of Current speech left-to-right FIRST, even inside text already covered by Already on screen):\n"
        "   - Split at EVERY boundary where a sentence, speaker turn, or self-contained clause is syntactically/semantically complete AND subsequent words in Current speech already begin the next thought with enough context that the breakpoint is certain and will never need to be undone (1 concise sentence/thought per O:/T:; never lump multiple completed sentences into one O: or into R:).\n"
        "   - Output repeating O:<exact verbatim source slice> + T:<natural " + destLang + " translation, or S if already " + destLang + "> pairs for every confirmed leading unit, followed by R:<translation of ONLY the final trailing thought after the last confirmed breakpoint> (or R:S).\n"
        "   - Hold off splitting a boundary if it is still grammatically ambiguous or mid-clause (wait until trailing words make it certain).\n"
        "2) No confirmed internal breakpoint yet (Current speech is still one single subtitle thought):\n"
        "   - If P applies and <prev>+Current speech is one unit: P then O:<merged source> + T:<merged translation>.\n"
        "   - Otherwise output ONE line: A:<exact new suffix after Already-on-screen> (ONLY when Current speech remains one single subtitle thought and Already on screen accurately translates Previous speech), R:<full translation of Current speech; keep Already on screen's opening wording verbatim if accurate and still one single thought>, K (Already on screen already covers Current speech), or S (already " + destLang + ").\n"
        "Keep O: verbatim (preserve stutters/wording); write pure natural " + destLang + " in T:/A:/R: (omit trailing period on unfinished fragments; punctuate completed thoughts naturally); fix obvious ASR homophones using <scene>; never echo or invent names/content from <ctx>/<scene> not grounded in Current speech.";
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

std::string buildFastCaptionTranslateSystemPrompt(const std::string& destLang,
                                                  bool allowSameSentinel,
                                                  const std::string& sceneContextBlock) {
    std::string prompt = "Live subtitle translator to " + destLang + ".\n"
        "- Translate ONLY <text> faithfully; never repeat or extrapolate from <ctx>/<scene>.\n"
        "- Judge completeness purely from content: omit a trailing period if <text> ends mid-sentence; punctuate naturally when syntactically complete.\n"
        "- If <draft> is given: keep its opening verbatim and smoothly append new words; revise only if meaning changed.\n"
        "- Fix obvious ASR homophones using <scene>/<ctx> when confident. Plain text only (no Markdown/LaTeX).";
    if (!allowSameSentinel) {
        prompt += "\n- Always translate into " + destLang + ". Output ONLY the translation.";
    } else {
        prompt += "\n- Output ONLY [SAME] if <text> itself is already completely " + destLang +
                  "; for mixed speech translate foreign parts naturally. Output ONLY the translation or [SAME].";
    }
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

bool isDisjointPostActivityUtterance(const std::string& prevInterim, const std::string& nextText) {
    const std::string nPrev = normalizeCaptionCompareKey(prevInterim);
    const std::string nNext = normalizeCaptionCompareKey(nextText);
    if (nPrev.empty() || nNext.empty()) return false;
    if (nNext.find(nPrev) != std::string::npos || nPrev.find(nNext) != std::string::npos) return false;
    std::vector<uint32_t> pCps, nCps;
    for (size_t i = 0; i < nPrev.size(); ) pCps.push_back(decodeUtf8Codepoint(nPrev, i));
    for (size_t i = 0; i < nNext.size(); ) nCps.push_back(decodeUtf8Codepoint(nNext, i));
    size_t sharedHead = 0;
    while (sharedHead < pCps.size() && sharedHead < nCps.size() && pCps[sharedHead] == nCps[sharedHead]) ++sharedHead;
    if (sharedHead >= 3u) return pCps.size() >= 6u && nCps.size() + 3u < pCps.size();
    const auto& shorter = (pCps.size() <= nCps.size()) ? pCps : nCps;
    const auto& longer  = (pCps.size() <= nCps.size()) ? nCps : pCps;
    if (shorter.size() >= 6u && longer.size() >= 6u) {
        auto pack3 = [](const std::vector<uint32_t>& v, size_t i) -> uint64_t {
            return (static_cast<uint64_t>(v[i] & 0x1FFFFFu) << 42) |
                   (static_cast<uint64_t>(v[i + 1] & 0x1FFFFFu) << 21) |
                   static_cast<uint64_t>(v[i + 2] & 0x1FFFFFu);
        };
        std::unordered_set<uint64_t> longGrams;
        longGrams.reserve(longer.size());
        for (size_t i = 0; i + 3u <= longer.size(); ++i) longGrams.insert(pack3(longer, i));
        size_t hits = 0;
        const size_t total = shorter.size() - 2u;
        for (size_t i = 0; i < total; ++i) if (longGrams.find(pack3(shorter, i)) != longGrams.end()) ++hits;
        if (hits * 100u >= total * 35u) return false;
    }
    return true;
}

bool isUnrelatedTurnRewrite(const std::string& priorText, const std::string& candidateText) {
    const std::string oldNorm = normalizeCaptionCompareKey(priorText);
    const std::string newNorm = normalizeCaptionCompareKey(candidateText);
    if (oldNorm.empty() || newNorm.empty()) return false;
    if (newNorm.find(oldNorm) != std::string::npos) return false;

    std::vector<uint32_t> oldCps, newCps;
    for (size_t i = 0; i < oldNorm.size(); ) oldCps.push_back(decodeUtf8Codepoint(oldNorm, i));
    for (size_t i = 0; i < newNorm.size(); ) newCps.push_back(decodeUtf8Codepoint(newNorm, i));
    if (oldNorm.find(newNorm) != std::string::npos && newCps.size() * 2u >= oldCps.size()) return false;

    const size_t minLen = std::min(oldCps.size(), newCps.size());
    if (minLen < 4u) return oldCps.size() >= 8u && newCps.size() < 4u;
    if (minLen < 6u) {
        size_t head = 0;
        while (head < minLen && oldCps[head] == newCps[head]) ++head;
        return head * 2u < minLen;
    }

    const bool cjk = isUnspacedCjkUtf8(priorText) || isUnspacedCjkUtf8(candidateText);
    const size_t gramN = cjk ? 3u : ((minLen >= 24u) ? 5u : 3u);
    auto hashN = [&](const std::vector<uint32_t>& v, size_t start) -> uint64_t {
        uint64_t h = 14695981039346656037ULL;
        for (size_t k = 0; k < gramN; ++k) {
            h ^= static_cast<uint64_t>(v[start + k]);
            h *= 1099511628211ULL;
        }
        return h;
    };
    std::unordered_set<uint64_t> newGrams;
    newGrams.reserve(newCps.size());
    for (size_t i = 0; i + gramN <= newCps.size(); ++i) newGrams.insert(hashN(newCps, i));
    const size_t oldTotal = oldCps.size() - gramN + 1u;
    size_t oldHits = 0;
    for (size_t i = 0; i < oldTotal; ++i) {
        if (newGrams.find(hashN(oldCps, i)) != newGrams.end()) ++oldHits;
    }
    return oldHits * 100u < oldTotal * 35u;
}

namespace {

std::vector<size_t> buildCpByteOffsets(const std::string& utf8) {
    std::vector<size_t> pos;
    pos.reserve(utf8.size());
    for (size_t bi = 0; bi < utf8.size(); ) {
        pos.push_back(bi);
        decodeUtf8Codepoint(utf8, bi);
    }
    return pos;
}

size_t byteToCpIndex(const std::vector<size_t>& cpOffsets, size_t bytePos) {
    return static_cast<size_t>(std::lower_bound(cpOffsets.begin(), cpOffsets.end(), bytePos) - cpOffsets.begin());
}

bool isWordCharCp(uint32_t cp) {
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
           (cp >= '0' && cp <= '9') || (cp >= 0x0080u && isUnicodeLetterCp(cp));
}

bool isTerminalSentencePunctCp(uint32_t cp) {
    return cp == '.' || cp == '?' || cp == '!' ||
           cp == 0x3002u || cp == 0xFF1Fu || cp == 0xFF01u ||
           cp == 0x061Fu || cp == 0x06D4u || cp == 0x0964u;
}

} // namespace

std::string buildCommittedTurnAnchor(const std::vector<CaptionCommittedLine>& newlyCommitted) {
    if (newlyCommitted.empty()) return {};
    const std::string lastNorm = normalizeCaptionCompareKey(newlyCommitted.back().orig);
    if (lastNorm.empty()) return {};
    const auto cpBytes = buildCpByteOffsets(lastNorm);
    const size_t anchorCps = std::min<size_t>(16u, cpBytes.size());
    return lastNorm.substr(cpBytes[cpBytes.size() - anchorCps]);
}

size_t findUncommittedTurnTailByteOffset(const std::string& fullText,
                                         size_t committedNormCps,
                                         const std::string& committedAnchor,
                                         const std::string& uncommittedTailHint) {
    if (committedNormCps == 0) {
        size_t s = 0;
        while (s < fullText.size() && (fullText[s] == ' ' || fullText[s] == '\t' || fullText[s] == '\r' || fullText[s] == '\n')) ++s;
        return s;
    }

    size_t targetCps = committedNormCps;
    bool matchedAnchor = false;
    bool matchedAnchorHead = false;
    if (!committedAnchor.empty() || !uncommittedTailHint.empty()) {
        const std::string fullNorm = normalizeCaptionCompareKey(fullText);
        if (!fullNorm.empty()) {
            const auto fullCpBytes = buildCpByteOffsets(fullNorm);
            auto findClosest = [&](const std::string& needle, bool useEnd, bool allowZero,
                                   size_t refCps, size_t maxDist, size_t& outCps) -> bool {
                if (needle.empty()) return false;
                size_t sb = 0, bestCps = 0, bestDist = maxDist;
                bool hit = false;
                while (sb < fullNorm.size()) {
                    const size_t f = fullNorm.find(needle, sb);
                    if (f == std::string::npos) break;
                    const size_t pc = byteToCpIndex(fullCpBytes, useEnd ? (f + needle.size()) : f);
                    const size_t d = (pc >= refCps) ? (pc - refCps) : (refCps - pc);
                    if ((allowZero || pc > 0) && d < bestDist) { bestDist = d; bestCps = pc; hit = true; }
                    size_t nb = f;
                    decodeUtf8Codepoint(fullNorm, nb);
                    sb = nb;
                }
                if (hit) outCps = bestCps;
                return hit;
            };

            const auto aPos = buildCpByteOffsets(committedAnchor);
            if (!committedAnchor.empty()) {
                if (findClosest(committedAnchor, true, false, committedNormCps, static_cast<size_t>(-1), targetCps)) {
                    matchedAnchor = true;
                } else {
                    for (size_t tc : { size_t{ 10u }, size_t{ 7u }, size_t{ 4u }, size_t{ 3u } }) {
                        if (matchedAnchor || aPos.size() <= tc) continue;
                        const size_t lim = (tc >= 7u) ? 13u : ((tc >= 4u) ? 7u : 5u);
                        matchedAnchor = findClosest(
                            committedAnchor.substr(aPos[aPos.size() - tc]), true, false, committedNormCps, lim, targetCps);
                    }
                }
            }

            const size_t driftLim = std::max<size_t>(36u, committedNormCps / 4u);
            if (!matchedAnchor && !uncommittedTailHint.empty()) {
                const std::string tailNorm = normalizeCaptionCompareKey(uncommittedTailHint);
                const auto tPos = buildCpByteOffsets(tailNorm);
                if (tPos.size() >= 6u) {
                    const size_t fullHead = std::min<size_t>(16u, tPos.size());
                    for (size_t hc : { fullHead, size_t{ 10u }, size_t{ 7u } }) {
                        if (matchedAnchor || hc < 6u || hc > tPos.size()) continue;
                        const std::string head = (hc < tPos.size()) ? tailNorm.substr(0, tPos[hc]) : tailNorm;
                        const size_t lim = (hc >= 12u) ? static_cast<size_t>(-1) : driftLim;
                        matchedAnchor = findClosest(head, false, false, committedNormCps, lim, targetCps);
                    }
                }
            }

            if (!matchedAnchor && !committedAnchor.empty()) {
                const size_t refStart = (committedNormCps > aPos.size()) ? (committedNormCps - aPos.size()) : 0u;
                for (size_t hc : { size_t{ 10u }, size_t{ 7u } }) {
                    if (matchedAnchorHead || aPos.size() <= hc) continue;
                    size_t startCps = 0;
                    const size_t lim = (hc >= 10u) ? std::max<size_t>(48u, driftLim) : driftLim;
                    if (findClosest(committedAnchor.substr(0, aPos[hc]), false, true, refStart, lim, startCps)) {
                        targetCps = std::min(fullCpBytes.size(), startCps + aPos.size());
                        matchedAnchorHead = true;
                    }
                }
            }
        }
    }

    struct BoundarySnap { size_t i = 0; uint32_t prev = 0; bool dq = false, sq = false; };
    BoundarySnap snapEnd, snapTerm;
    size_t i = 0, seen = 0;
    uint32_t lastWordCp = 0, prevRawCp = 0;
    bool doubleQuoteOdd = false, singleQuoteOdd = false;
    while (i < fullText.size() && seen < targetCps) {
        const uint32_t cp = decodeUtf8Codepoint(fullText, i);
        if (cp == '"') doubleQuoteOdd = !doubleQuoteOdd;
        else if (cp == '\'' && !isWordCharCp(prevRawCp)) singleQuoteOdd = !singleQuoteOdd;
        if (isWordCharCp(cp)) {
            ++seen;
            lastWordCp = cp;
            if (matchedAnchorHead && seen + 2u >= targetCps && seen < targetCps && i < fullText.size()) {
                size_t p = i;
                const uint32_t ncp = decodeUtf8Codepoint(fullText, p);
                if (!isWordCharCp(ncp)) {
                    snapEnd = BoundarySnap{ i, cp, doubleQuoteOdd, singleQuoteOdd };
                    if (isTerminalSentencePunctCp(ncp)) snapTerm = snapEnd;
                }
            }
        }
        prevRawCp = cp;
    }
    if (seen < targetCps || i >= fullText.size()) return fullText.size();

    if (matchedAnchorHead) {
        size_t p = i;
        const uint32_t nextCp = decodeUtf8Codepoint(fullText, p);
        if (snapTerm.i != 0 && !isTerminalSentencePunctCp(nextCp)) {
            i = snapTerm.i; prevRawCp = snapTerm.prev;
            doubleQuoteOdd = snapTerm.dq; singleQuoteOdd = snapTerm.sq;
            matchedAnchor = true;
        } else if (snapEnd.i != 0 && isWordCharCp(nextCp) && !isCjkIdeographCp(nextCp) && !isKanaCp(nextCp)) {
            i = snapEnd.i; prevRawCp = snapEnd.prev;
            doubleQuoteOdd = snapEnd.dq; singleQuoteOdd = snapEnd.sq;
            matchedAnchor = true;
        }
    }

    // On raw-count fallback (unmatched anchor), never slice mid-word, mid-contraction, mid-hyphen, or mid-decimal.
    if (!matchedAnchor && lastWordCp != 0 && !isCjkIdeographCp(lastWordCp) && !isKanaCp(lastWordCp)) {
        while (i < fullText.size()) {
            size_t probe = i;
            const uint32_t cp = decodeUtf8Codepoint(fullText, probe);
            if (isWordCharCp(cp) && !isCjkIdeographCp(cp) && !isKanaCp(cp)) {
                i = probe;
                prevRawCp = cp;
                continue;
            }
            if ((cp == '\'' || cp == 0x2019u || cp == '-' || cp == '.') && probe < fullText.size()) {
                size_t p2 = probe;
                const uint32_t ncp = decodeUtf8Codepoint(fullText, p2);
                if (isWordCharCp(ncp) && !isCjkIdeographCp(ncp) && !isKanaCp(ncp)) {
                    i = p2;
                    prevRawCp = ncp;
                    continue;
                }
            }
            break;
        }
    }

    // Advance past trailing punctuation/closing quotes glued to the committed line, then whitespace.
    bool sawSpace = false, sawTerminalPunct = isTerminalSentencePunctCp(prevRawCp);
    while (i < fullText.size()) {
        size_t probe = i;
        const uint32_t cp = decodeUtf8Codepoint(fullText, probe);
        if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0x3000u) {
            sawSpace = true;
            i = probe;
            continue;
        }
        if (sawSpace) break;
        const bool isOpeningAsciiDoubleQuote = (cp == '"' && !doubleQuoteOdd && sawTerminalPunct);
        const bool isOpeningAsciiSingleQuote = (cp == '\'' && !singleQuoteOdd && sawTerminalPunct);
        const bool isWordOrOpen =
            isWordCharCp(cp) || isOpeningAsciiDoubleQuote || isOpeningAsciiSingleQuote ||
            cp == '(' || cp == '[' || cp == '$' || cp == '@' || cp == '#' ||
            cp == 0x00A1u || cp == 0x00BFu || cp == 0x00ABu ||
            cp == 0x201Cu || cp == 0x2018u || cp == 0x3008u || cp == 0x300Au ||
            cp == 0x300Cu || cp == 0x300Eu || cp == 0x3010u || cp == 0x3014u ||
            cp == 0xFF08u || cp == 0xFF3Bu;
        if (isWordOrOpen) break;
        if (cp == '"') doubleQuoteOdd = !doubleQuoteOdd;
        else if (cp == '\'') singleQuoteOdd = !singleQuoteOdd;
        if (isTerminalSentencePunctCp(cp)) sawTerminalPunct = true;
        i = probe;
    }
    return i;
}

std::string sliceUncommittedTurnTail(const std::string& fullText,
                                     size_t committedNormCps,
                                     const std::string& committedAnchor,
                                     const std::string& uncommittedTailHint) {
    const size_t cut = findUncommittedTurnTailByteOffset(fullText, committedNormCps, committedAnchor, uncommittedTailHint);
    return (cut < fullText.size()) ? trimAscii(fullText.substr(cut)) : std::string{};
}

size_t advanceCommittedTurnCursor(const std::string& fullText,
                                  size_t prevCommittedNormCps,
                                  const std::vector<CaptionCommittedLine>& newlyCommitted) {
    if (newlyCommitted.empty()) return prevCommittedNormCps;
    size_t added = 0;
    for (const auto& line : newlyCommitted) added += countUtf8Codepoints(normalizeCaptionCompareKey(line.orig));
    const size_t expectedEndCps = prevCommittedNormCps + added;
    const std::string fullNorm = normalizeCaptionCompareKey(fullText);
    const auto fullCpBytes = buildCpByteOffsets(fullNorm);
    const size_t fullTotalCps = fullCpBytes.size();
    const std::string anchor = buildCommittedTurnAnchor(newlyCommitted);
    if (!anchor.empty() && !fullNorm.empty()) {
        const size_t maxDrift = std::max<size_t>(32u, added / 3u);
        auto tryAnchor = [&](const std::string& anc, size_t driftLim) -> size_t {
            const size_t ancCps = countUtf8Codepoints(anc);
            if (ancCps == 0) return 0;
            const size_t minStartCp = (expectedEndCps > ancCps + driftLim) ? (expectedEndCps - ancCps - driftLim) : 0u;
            size_t searchByte = (minStartCp < fullCpBytes.size()) ? fullCpBytes[minStartCp] : fullNorm.size();
            size_t bestEndCps = 0, bestDist = static_cast<size_t>(-1);
            while (searchByte < fullNorm.size()) {
                const size_t foundByte = fullNorm.find(anc, searchByte);
                if (foundByte == std::string::npos) break;
                const size_t endCps = byteToCpIndex(fullCpBytes, foundByte + anc.size());
                if (endCps > expectedEndCps + driftLim) break;
                if (endCps > prevCommittedNormCps) {
                    const size_t dist = (endCps >= expectedEndCps) ? (endCps - expectedEndCps) : (expectedEndCps - endCps);
                    if (dist < bestDist) { bestDist = dist; bestEndCps = endCps; }
                }
                size_t nextB = foundByte;
                decodeUtf8Codepoint(fullNorm, nextB);
                searchByte = nextB;
            }
            return (bestDist <= driftLim && bestEndCps > prevCommittedNormCps) ? std::min(bestEndCps, fullTotalCps) : 0u;
        };
        if (const size_t hit = tryAnchor(anchor, maxDrift); hit > 0) return hit;
        const auto ancPos = buildCpByteOffsets(anchor);
        for (size_t tc : { size_t{ 10u }, size_t{ 7u }, size_t{ 5u }, size_t{ 4u } }) {
            if (ancPos.size() > tc) {
                const size_t lim = (tc >= 7u) ? maxDrift : std::min<size_t>(maxDrift, 14u);
                if (const size_t hit = tryAnchor(anchor.substr(ancPos[ancPos.size() - tc]), lim); hit > 0) return hit;
            }
        }
    }
    return std::min(expectedEndCps, fullTotalCps);
}

} // namespace hoverdict
