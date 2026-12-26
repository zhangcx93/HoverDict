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
        "Input: optional <prev> (preceding subtitle line, possibly cut mid-sentence by an audio pause) and <speech>.\n"
        "Output JSON: {\"same_lang\": boolean, \"merge_prev\": boolean, \"lines\": [{\"o\": string, \"t\": string}, ...]}.\n"
        "Rules:\n"
        "1. If <speech> ITSELF is already completely in " + destLang + ": set \"same_lang\": true, \"merge_prev\": false, \"lines\": [].\n"
        "2. Set \"merge_prev\": true ONLY when <prev> ends mid-clause AND <speech> directly completes that exact sentence (put combined <prev>+clause in lines[0].\"o\" and full translation in lines[0].\"t\"; later sentences in lines[1..]). Otherwise \"merge_prev\": false and NEVER repeat <prev>.\n"
        "3. Split long speech/dialogue into concise readable subtitle lines (1-2 sentences or 1 complete thought per line; never split mid-clause). Keep \"o\" in source language; write natural pure " + destLang + " in \"t\". Fix obvious ASR homophones using <scene>, but never invent names/content from <scene> not spoken in <speech>. Plain text only (no Markdown/LaTeX).\n"
        "Examples:\n"
        "- <speech>First point. Let's check the data</speech> -> {\"same_lang\":false,\"merge_prev\":false,\"lines\":[{\"o\":\"First point.\",\"t\":\"<" + destLang + " 1>\"},{\"o\":\"Let's check the data\",\"t\":\"<" + destLang + " 2>\"}]}\n"
        "- <prev>Because the cache</prev> + <speech>was cold, latency spiked.</speech> -> {\"same_lang\":false,\"merge_prev\":true,\"lines\":[{\"o\":\"Because the cache was cold, latency spiked.\",\"t\":\"<merged " + destLang + ">\"}]}";
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

std::string buildGeminiLiveDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock) {
    std::string prompt = "Live simultaneous subtitle segmenter and translator to " + destLang + ".\n"
        "Input: optional <ctx>, optional <prev> (immediately preceding line, possibly cut mid-sentence by an audio pause), and current speech (status: live or final).\n"
        "1) \"merge_prev\": true ONLY when <prev> is incomplete/dangling AND Current speech directly completes that clause (put FULL merged <prev>+completing clause as completed[0] with FULL " + destLang + " translation). Otherwise false and NEVER repeat <prev>.\n"
        "2) Break long speech & dialogue turns semantically (1-2 sentences or 1 complete thought/turn per line):\n"
        "   - status=\"live\": move finished leading sentences/turns into \"completed\" ONLY when more speech already follows (never commit comma fragments); set live_op/live_t for the remaining unfinished tail (\"append\"=ONLY new suffix after Already-on-screen when completed is empty & !merge_prev; \"keep\"=unchanged; \"replace\"=full tail translation; \"already_target_lang\"=tail already " + destLang + ").\n"
        "   - status=\"final\": put ALL remaining speech into \"completed\" and set live_op=\"keep\", live_t=\"\".\n"
        "3) Natural pure " + destLang + " (t=\"\" ONLY if o itself is already " + destLang + "). If Already on screen is given and accurate, keep its opening wording. Fix obvious ASR homophones using <scene>; never echo or invent names/content from <ctx>/<scene> not grounded in Current speech. Plain text only.";
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

std::string buildGeminiHeliumDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock) {
    std::string prompt = "Live subtitle segmenter & translator to " + destLang + ". Output ONLY tagged lines (no markdown, no JSON, no extra text):\n"
        "Optional line 1: P (ONLY if <prev> was cut mid-clause AND Current speech directly completes that exact sentence; first O:/T: MUST cover ALL of <prev>+completing clause; omit P otherwise and NEVER repeat <prev>).\n"
        "On status=live:\n"
        "- No split: output ONE line: A:<exact new suffix to append after Already-on-screen> (preferred when extending cleanly), R:<full live translation; if Already on screen is accurate at the start, keep its opening wording verbatim and revise only where grammar/meaning requires>, K (keep Already-on-screen), or S (already " + destLang + ").\n"
        "- Split (when a leading sentence/dialogue turn finished and more speech follows; never commit incomplete clauses/comma fragments): repeating O:<exact verbatim source> + T:<translation or S> pairs, then R:<remaining tail translation> (or S).\n"
        "On status=final:\n"
        "- Already " + destLang + ": S\n"
        "- Single subtitle line (100% of speech, or <prev>+Current if P): T:<translation> (if Already on screen is given and accurate, keep its opening wording)\n"
        "- Multiple natural subtitle lines (1-2 sentences or 1 complete thought/turn per line): repeating O:<exact verbatim source> + T:<translation or S> pairs (never mix bare T: with O:/T: pairs).\n"
        "Keep O: verbatim (preserve stutters/wording); write pure natural " + destLang + " in T:/A:/R: fixing obvious ASR homophones using <scene>; never echo or invent names/content from <ctx>/<scene> not grounded in Current speech.";
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

std::string buildFastCaptionTranslateSystemPrompt(const std::string& destLang,
                                                  bool allowSameSentinel,
                                                  const std::string& sceneContextBlock) {
    std::string prompt = "Live subtitle translator to " + destLang + ".\n"
        "- Translate ONLY <text> faithfully; never repeat or extrapolate from <ctx>/<scene>.\n"
        "- status=\"live\": incomplete fragment, omit trailing period unless present. status=\"final\": natural punctuation.\n"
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

} // namespace hoverdict
