#include "caption/caption_text_format.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_stream_align.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstring>
#include <unordered_set>
#include <vector>

namespace hoverdict {

namespace {

bool isAsciiAlnumCh(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool isInlineIdentByte(unsigned char u) {
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
           (u >= '0' && u <= '9') || u == '_' || u >= 0x80u;
}

bool hasMarkdownSyntax(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '`' || c == '[' || c == '*') return true;
        if ((c == '_' || c == '~') && i + 1 < s.size() && s[i + 1] == c) return true;
        if (c == '-' && i + 1 < s.size() && s[i + 1] == ' ' &&
            (i == 0 || s[i - 1] == '\n' || s[i - 1] == ' ' || s[i - 1] == '\t')) {
            return true;
        }
    }
    return false;
}

std::string stripSafeInlineMarkdown(const std::string& in, bool streamingPartial) {
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    bool atLineLead = true;
    while (i < in.size()) {
        if (atLineLead) {
            size_t ws = i;
            while (ws < in.size() && (in[ws] == ' ' || in[ws] == '\t')) ++ws;
            if (ws + 2 <= in.size() && in[ws] == '-' && in[ws + 1] == ' ') {
                i = ws + 2;
                while (i < in.size() && (in[i] == ' ' || in[i] == '\t')) ++i;
                atLineLead = false;
                continue;
            }
            atLineLead = false;
        }
        if (in[i] == '\n') {
            out.push_back(in[i++]);
            atLineLead = true;
            continue;
        }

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

        if ((in[i] == '*' || in[i] == '_' || in[i] == '~') &&
            i + 1 < in.size() && in[i + 1] == in[i]) {
            const char d = in[i];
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

        if (in[i] == '*' && i + 1 < in.size() && in[i + 1] != '*' &&
            in[i + 1] != ' ' && in[i + 1] != '\t' && in[i + 1] != '\r' && in[i + 1] != '\n' &&
            (i == 0 || !isInlineIdentByte(static_cast<unsigned char>(in[i - 1])))) {
            size_t close = i + 2;
            size_t foundClose = std::string::npos;
            while (close < in.size() && in[close] != '\n' && in[close] != '\r') {
                if (in[close] == '*' && close + 1 < in.size() && in[close + 1] == '*') {
                    close += 2;
                    continue;
                }
                if (in[close] == '*' &&
                    in[close - 1] != ' ' && in[close - 1] != '\t' && in[close - 1] != '*' &&
                    (close + 1 >= in.size() || !isInlineIdentByte(static_cast<unsigned char>(in[close + 1])))) {
                    foundClose = close;
                    break;
                }
                ++close;
            }
            if (foundClose != std::string::npos) {
                out.append(in, i + 1, foundClose - (i + 1));
                i = foundClose + 1;
                continue;
            }
        }

        out.push_back(in[i++]);
    }

    if (streamingPartial && !out.empty() && (out.back() == '*' || out.back() == '~')) {
        if (out.size() == 1 || out[out.size() - 2] == ' ') out.pop_back();
    }
    return out;
}

void stripXmlBlock(std::string& s, const char* openTag, const char* closeTag) {
    if (s.find('<') == std::string::npos) return;
    const size_t openLen = std::strlen(openTag);
    const size_t closeLen = std::strlen(closeTag);
    while (true) {
        const std::string lo = toLowerAscii(s);
        const size_t p = lo.find(openTag);
        if (p == std::string::npos) break;
        const size_t q = lo.find(closeTag, p + openLen);
        if (q != std::string::npos) s.erase(p, (q + closeLen) - p);
        else s.erase(p, openLen);
    }
}

} // namespace

std::string stripWireProtocolArtifacts(const std::string& s) {
    size_t lead = 0;
    while (lead < s.size() && (s[lead] == ' ' || s[lead] == '\t')) ++lead;
    if (lead + 3u < s.size() && (s[lead] == '*' || s[lead] == '-' || s[lead] == '+') &&
        (s[lead + 1u] == ' ' || s[lead + 1u] == '\t')) {
        size_t b = lead + 1u;
        while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
        if (b + 1u < s.size() && s[b] == '*' && s[b + 1u] == '*') return {};
    }
    if (s.find("{}") == std::string::npos && s.find(':') == std::string::npos) return s;
    auto isIdentAscii = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_';
    };
    auto matchOneSpk = [&](size_t pos, size_t& outEnd) -> bool {
        if (pos + 4u >= s.size()) return false;
        if ((s[pos] != 's' && s[pos] != 'S') ||
            (s[pos + 1u] != 'p' && s[pos + 1u] != 'P') ||
            (s[pos + 2u] != 'k' && s[pos + 2u] != 'K') ||
            s[pos + 3u] != ':' || s[pos + 4u] < '0' || s[pos + 4u] > '9') {
            return false;
        }
        size_t j = pos + 4u;
        while (j < s.size() && j - (pos + 4u) < 3u && s[j] >= '0' && s[j] <= '9') ++j;
        if (j < s.size() && s[j] >= '0' && s[j] <= '9') return false;
        outEnd = j;
        return true;
    };
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '{' && i + 1u < s.size() && s[i + 1u] == '}') {
            i += 2u;
            while (i < s.size() && s[i] == ' ') ++i;
            if (!out.empty() && out.back() != ' ' && i < s.size()) out.push_back(' ');
            continue;
        }
        if (i == 0 || !isIdentAscii(s[i - 1u])) {
            size_t endK = i, nextEnd = 0;
            while (matchOneSpk(endK, nextEnd)) endK = nextEnd;
            if (endK > i && (endK == s.size() || !isIdentAscii(s[endK]))) {
                i = endK;
                while (i < s.size() && s[i] == ' ') ++i;
                if (!out.empty() && out.back() != ' ' && i < s.size()) out.push_back(' ');
                continue;
            }
        }
        out.push_back(s[i++]);
    }
    return trimAscii(out);
}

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

bool isDisjointPostActivityUtterance(const std::string& prevInterim, const std::string& nextText) {
    const std::string nPrev = normalizeCaptionCompareKey(prevInterim);
    const std::string nNext = normalizeCaptionCompareKey(nextText);
    if (nPrev.empty() || nNext.empty()) return false;
    std::vector<uint32_t> pCps, nCps;
    for (size_t i = 0; i < nPrev.size(); ) pCps.push_back(decodeUtf8Codepoint(nPrev, i));
    for (size_t i = 0; i < nNext.size(); ) nCps.push_back(decodeUtf8Codepoint(nNext, i));
    if (pCps.empty() || nCps.empty()) return false;
    const auto& shorter = (pCps.size() <= nCps.size()) ? pCps : nCps;
    const auto& longer  = (pCps.size() <= nCps.size()) ? nCps : pCps;
    if ((shorter.size() >= 4u || longer.size() <= shorter.size() + 4u) &&
        (nNext.find(nPrev) != std::string::npos || nPrev.find(nNext) != std::string::npos)) {
        return false;
    }
    size_t sharedHead = 0;
    while (sharedHead < pCps.size() && sharedHead < nCps.size() && pCps[sharedHead] == nCps[sharedHead]) ++sharedHead;
    if (sharedHead >= 3u && shorter.size() < 10u) return pCps.size() >= 6u && nCps.size() + 3u < pCps.size();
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

bool isSameLanguageCaptionSentinel(const std::string& raw) {
    const std::string lo = toLowerAscii(trimAscii(raw));
    return lo == "[same]" || lo == "[same_lang]" || lo == "[no_translation]";
}

std::string cleanTranslatedCaptionOutput(std::string raw, bool streamingPartial) {
    raw = ai_detail::stripThinkBlocks(std::move(raw));
    if (isSameLanguageCaptionSentinel(raw)) return {};
    stripXmlBlock(raw, "<scene>", "</scene>");
    stripXmlBlock(raw, "<ctx>", "</ctx>");
    stripXmlBlock(raw, "<draft>", "</draft>");
    raw = trimAscii(raw);
    if (isSameLanguageCaptionSentinel(raw)) return {};
    if (asciiStartsWithIgnoreCase(raw, "<text")) {
        const size_t gt = raw.find('>');
        if (gt != std::string::npos && gt <= 32 && (gt == 5 || raw[5] == ' ')) {
            raw = trimAscii(raw.substr(gt + 1));
        } else if (streamingPartial && raw.size() <= 32 && (raw.size() == 5 || raw[5] == ' ')) {
            return {};
        }
    } else if (streamingPartial && !raw.empty() && raw.front() == '<' && raw.size() < 7) {
        const std::string lowHead = toLowerAscii(raw);
        for (const char* tag : { "<text", "<ctx>", "<scene>", "<draft>" }) {
            if (std::strncmp(tag, lowHead.c_str(), lowHead.size()) == 0) return {};
        }
    }
    if (raw.size() >= 7 && asciiStartsWithIgnoreCase(raw.substr(raw.size() - 7), "</text>")) {
        raw = trimAscii(raw.substr(0, raw.size() - 7));
    } else if (streamingPartial && !raw.empty()) {
        static constexpr const char* kCloseTag = "</text>";
        for (size_t k = std::min<size_t>(6, raw.size()); k >= 1; --k) {
            if (std::strncmp(kCloseTag, toLowerAscii(raw.substr(raw.size() - k)).c_str(), k) == 0) {
                raw = trimAscii(raw.substr(0, raw.size() - k));
                break;
            }
        }
    }
    if (isSameLanguageCaptionSentinel(raw)) return {};
    raw = sanitizeCaptionTranscript(std::move(raw), streamingPartial, /*isTranslation=*/true);
    if (asciiStartsWithIgnoreCase(raw, "t:")) raw = trimAscii(raw.substr(2));
    else if (asciiStartsWithIgnoreCase(raw, "translation:")) raw = trimAscii(raw.substr(12));
    if (raw.size() >= 2 &&
        ((raw.front() == '"' && raw.back() == '"') || (raw.front() == '\'' && raw.back() == '\''))) {
        raw = trimAscii(raw.substr(1, raw.size() - 2));
    }
    if (isSameLanguageCaptionSentinel(raw)) return {};
    return raw;
}

bool endsWithSentenceTerminalPunct(const std::string& s) {
    std::string t = trimAscii(s);
    while (!t.empty()) {
        if (t.back() == '"' || t.back() == '\'' || t.back() == ')' || t.back() == ']') {
            t.pop_back();
            continue;
        }
        bool poppedUtf8Closer = false;
        for (const char* q : { "\xE2\x80\x9D", "\xE2\x80\x99", "\xE3\x80\x8D", "\xE3\x80\x8F", "\xEF\xBC\x89", "\xE3\x80\x91", "\xE3\x80\x8B" }) {
            const size_t n = std::strlen(q);
            if (t.size() >= n && t.compare(t.size() - n, n, q) == 0) {
                t.erase(t.size() - n);
                poppedUtf8Closer = true;
                break;
            }
        }
        if (!poppedUtf8Closer) break;
    }
    if (t.empty()) return false;
    const char last = t.back();
    if (last == '?' || last == '!') return true;
    if (last == '.' && (t.size() < 2 || t[t.size() - 2] != '.')) return true;
    static constexpr const char* kTerms[] = {
        "\xE3\x80\x82", "\xEF\xBC\x9F", "\xEF\xBC\x81",
        "\xD8\x9F", "\xDB\x94", "\xE0\xA5\xA4"
    };
    for (const char* p : kTerms) {
        const size_t n = std::strlen(p);
        if (t.size() >= n && t.compare(t.size() - n, n, p) == 0) return true;
    }
    return false;
}

} // namespace hoverdict
