#include "caption/caption_context.h"
#include "ai/ai_chat_transport.h"
#include "ai/model_manager.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/display.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_set>
#include <vector>

namespace hoverdict {

namespace {

constexpr size_t kMaxTopicBytes     = 160;
constexpr size_t kMaxGlossaryBytes  = 420;
constexpr size_t kMaxAsrHintBytes   = 200;
constexpr size_t kMaxAsrPromptBytes = 220;
constexpr size_t kMaxGlossaryItems  = 12;
constexpr size_t kMaxAsrHintItems   = 12;

bool isPlaceholderContextValue(const std::string& raw) {
    const std::string lo = toLowerAscii(trimAscii(raw));
    return lo.empty() || lo == "none" || lo == "n/a" || lo == "na" || lo == "null" ||
           lo == "unknown" || lo == "-" || lo == "[]" || lo == "(none)" || lo == "none.";
}

std::string normalizeTermDedupKey(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, i);
        if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) out.push_back(static_cast<char>(cp));
        else if (cp >= 'A' && cp <= 'Z') out.push_back(static_cast<char>(cp + 32));
        else if (cp > 0x7Fu && isUnicodeLetterCp(cp)) encodeUtf8Codepoint(toLowerCodepoint(cp), out);
    }
    return out;
}

std::string cleanSingleLineFragment(std::string s) {
    s = ai_detail::stripThinkBlocks(std::move(s));
    if (size_t openThink = s.find("<think>"); openThink != std::string::npos) s.erase(openThink);
    s = neutralizeCaptionPromptTags(std::move(s));
    for (char& c : s) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    }
    std::string out;
    out.reserve(s.size());
    bool prevSpace = false;
    for (char c : s) {
        if (c == '*' || c == '`') continue;
        if (c == ' ') {
            if (!out.empty() && !prevSpace) { out.push_back(' '); prevSpace = true; }
        } else {
            out.push_back(c);
            prevSpace = false;
        }
    }
    out = trimAscii(out);
    while (!out.empty() && (out.front() == '-' || out.front() == ':' || out.front() == ' ')) {
        out.erase(out.begin());
    }
    if (out.size() >= 3 && out[0] >= '0' && out[0] <= '9') {
        size_t d = 1;
        while (d < out.size() && d < 3 && out[d] >= '0' && out[d] <= '9') ++d;
        if (d + 1 < out.size() && (out[d] == '.' || out[d] == ')') && out[d + 1] == ' ') {
            out = trimAscii(out.substr(d + 2));
        }
    }
    if (out.size() >= 2 &&
        ((out.front() == '"' && out.back() == '"') || (out.front() == '\'' && out.back() == '\''))) {
        out = trimAscii(out.substr(1, out.size() - 2));
    }
    return isPlaceholderContextValue(out) ? std::string{} : out;
}

std::string sanitizeTopicLine(std::string s, size_t maxBytes) {
    std::string out = cleanSingleLineFragment(std::move(s));
    if (out.size() > maxBytes) {
        out = trimAscii(truncateUtf8Bytes(out, maxBytes));
        while (!out.empty() && (out.back() == ';' || out.back() == ',' || out.back() == '=' || out.back() == '(')) {
            out.pop_back();
            out = trimAscii(out);
        }
    }
    return out;
}

struct GlossaryEntry {
    std::string canonical;
    std::string dedupKey;
    std::string formatted;
    bool hasAsrTrap = false;
};

std::string extractCanonicalLhsTerm(const std::string& lhs, bool* outHasParen = nullptr) {
    if (outHasParen) *outHasParen = false;
    size_t parenPos = lhs.find('(');
    const size_t fullWidthParen = lhs.find("\xEF\xBC\x88"); // （
    if (fullWidthParen != std::string::npos && (parenPos == std::string::npos || fullWidthParen < parenPos)) {
        parenPos = fullWidthParen;
    }
    if (parenPos == std::string::npos) return trimAscii(lhs);
    if (outHasParen) *outHasParen = true;
    return trimAscii(lhs.substr(0, parenPos));
}

std::vector<GlossaryEntry> parseGlossaryEntries(const std::string& raw) {
    std::vector<GlossaryEntry> entries;
    std::unordered_set<std::string> seen;
    for (size_t pos = 0; pos < raw.size(); ) {
        size_t sep = raw.find(';', pos);
        if (sep == std::string::npos) sep = raw.size();
        std::string item = cleanSingleLineFragment(raw.substr(pos, sep - pos));
        pos = sep + 1;
        if (item.empty()) continue;

        const size_t eq = item.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= item.size()) continue;
        std::string lhs = trimAscii(item.substr(0, eq));
        std::string rhs = trimAscii(item.substr(eq + 1));
        if (lhs.empty() || rhs.empty() || isPlaceholderContextValue(lhs) || isPlaceholderContextValue(rhs)) continue;
        if (lhs.find('(') != std::string::npos && lhs.find(')') == std::string::npos) continue;
        if (lhs.find("\xEF\xBC\x88") != std::string::npos && lhs.find("\xEF\xBC\x89") == std::string::npos) continue;

        bool hasParen = false;
        const std::string canonical = extractCanonicalLhsTerm(lhs, &hasParen);
        const std::string key = normalizeTermDedupKey(canonical);
        const std::string rhsKey = normalizeTermDedupKey(rhs);
        if (key.empty() || rhsKey.empty()) continue;
        // Drop trivial X=X identity mappings unless LHS records an `(ASR:misheard)` phonetic trap
        if (!hasParen && key == rhsKey) continue;
        if (!seen.insert(key).second) continue;

        std::string formatted = lhs + "=" + rhs;
        if (formatted.size() <= 96) {
            entries.push_back(GlossaryEntry{ canonical, key, std::move(formatted), hasParen });
        }
    }
    return entries;
}

template <typename T, typename Fn>
std::string packDelimitedItems(const std::vector<T>& items, size_t maxItems, size_t maxBytes,
                               const char* sep, Fn&& getText) {
    std::string out;
    const size_t sepLen = std::strlen(sep);
    size_t count = 0;
    for (const auto& item : items) {
        if (count >= maxItems) break;
        const std::string& s = getText(item);
        const size_t addLen = (out.empty() ? 0 : sepLen) + s.size();
        if (out.size() + addLen > maxBytes) { if (!out.empty()) continue; else break; }
        if (!out.empty()) out += sep;
        out += s;
        ++count;
    }
    return out;
}

std::string packGlossaryEntries(const std::vector<GlossaryEntry>& entries,
                                size_t maxItems = kMaxGlossaryItems, size_t maxBytes = kMaxGlossaryBytes) {
    return packDelimitedItems(entries, maxItems, maxBytes, "; ",
                              [](const GlossaryEntry& e) -> const std::string& { return e.formatted; });
}

std::vector<std::string> parseAsrHintItems(const std::string& raw) {
    std::vector<std::string> items;
    std::unordered_set<std::string> seen;
    std::string norm;
    norm.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ) {
        if (raw[i] == ';') { norm.push_back(','); ++i; }
        else if (i + 3 <= raw.size() && (raw.compare(i, 3, "\xEF\xBC\x8C") == 0 ||
                 raw.compare(i, 3, "\xE3\x80\x81") == 0 || raw.compare(i, 3, "\xEF\xBC\x9B") == 0)) {
            norm.push_back(','); i += 3;
        } else { norm.push_back(raw[i++]); }
    }
    for (size_t pos = 0; pos < norm.size(); ) {
        size_t sep = norm.find(',', pos);
        if (sep == std::string::npos) sep = norm.size();
        std::string tok = cleanSingleLineFragment(norm.substr(pos, sep - pos));
        pos = sep + 1;
        if (tok.empty()) continue;
        if (size_t eq = tok.find('='); eq != std::string::npos) tok = trimAscii(tok.substr(0, eq));
        tok = extractCanonicalLhsTerm(tok);
        if (tok.empty() || tok.size() > 48 || isPlaceholderContextValue(tok)) continue;
        if (countScriptsUtf8(tok).total() == 0) continue;
        if (tok.size() == 1 && static_cast<unsigned char>(tok[0]) < 0x80u) continue;
        const std::string key = normalizeTermDedupKey(tok);
        if (!key.empty() && seen.insert(key).second) items.push_back(std::move(tok));
    }
    return items;
}

std::string packAsrHintItems(const std::vector<std::string>& items, size_t maxItems, size_t maxBytes) {
    return packDelimitedItems(items, maxItems, maxBytes, ", ",
                              [](const std::string& s) -> const std::string& { return s; });
}

bool isGenericTopicStopword(const std::string& tok) {
    static const std::unordered_set<std::string> kStop = {
        "stream", "live", "livestream", "video", "watch", "watching", "episode", "show",
        "game", "gaming", "gameplay", "match", "pro", "player", "speaker", "host", "chat",
        "lecture", "tutorial", "course", "talk", "podcast", "meeting", "discussion", "clip",
        "korean", "english", "japanese", "chinese", "mandarin", "spanish", "french", "german",
        "russian", "arabic", "turkish", "with", "about", "from", "using", "into", "the", "and"
    };
    return kStop.find(tok) != kStop.end();
}

std::unordered_set<std::string> extractTopicDomainTokens(const std::string& topic) {
    std::unordered_set<std::string> toks;
    std::string cur;
    auto flush = [&]() {
        if (cur.size() >= 3 && !isGenericTopicStopword(cur)) toks.insert(cur);
        cur.clear();
    };
    for (size_t i = 0; i < topic.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(topic, i);
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) {
            flush();
            std::string cjk;
            encodeUtf8Codepoint(cp, cjk);
            toks.insert(std::move(cjk));
        } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            cur.push_back(static_cast<char>(cp));
        } else if (cp >= 'A' && cp <= 'Z') {
            cur.push_back(static_cast<char>(cp + 32));
        } else if (cp > 0x7Fu && isUnicodeLetterCp(cp)) {
            encodeUtf8Codepoint(toLowerCodepoint(cp), cur);
        } else {
            flush();
        }
    }
    flush();
    return toks;
}

bool didTopicSwitchDomain(const std::string& prevTopic, const std::string& nextTopic) {
    if (prevTopic.empty() || nextTopic.empty()) return false;
    const auto a = extractTopicDomainTokens(prevTopic);
    const auto b = extractTopicDomainTokens(nextTopic);
    if (a.empty() || b.empty()) return false;
    for (const auto& t : a) {
        if (b.find(t) != b.end()) return false;
    }
    return true;
}

bool isSelfOrShellWindowContext(const ScreenContext& sc) {
    if (sc.empty() || sc.surfaceKind == "desktop" || sc.surfaceKind == "taskbar") return true;
    const std::string lowProc = toLowerAscii(trimAscii(sc.processName));
    const std::string lowTitle = toLowerAscii(trimAscii(sc.windowTitle));
    if (lowProc.find("hoverdict") != std::string::npos || lowTitle == "hoverdict") return true;
    if (lowProc == "explorer.exe" && (lowTitle.empty() || lowTitle == "windows desktop" || lowTitle == "program manager")) {
        return true;
    }
    return lowProc.empty() && lowTitle.empty();
}

std::string stripBrowserChromeFromTitle(std::string title) {
    title = cleanSingleLineFragment(std::move(title));
    if (!title.empty() && title.front() == '(') {
        size_t rp = title.find(')');
        if (rp != std::string::npos && rp <= 6) {
            bool allDigits = (rp > 1);
            for (size_t k = 1; k < rp; ++k) {
                if (title[k] < '0' || title[k] > '9') { allDigits = false; break; }
            }
            if (allDigits) title = trimAscii(title.substr(rp + 1));
        }
    }
    static constexpr const char* kBrowserSuffixes[] = {
        " - google chrome", " - chrome", " - microsoft edge", " - edge",
        " - mozilla firefox", " - firefox", " - brave", " - arc", " - opera", " - safari",
        " \xE2\x80\x94 mozilla firefox", " - personal - microsoft\xE2\x80\x8B edge"
    };
    const std::string low = toLowerAscii(title);
    for (const char* suf : kBrowserSuffixes) {
        const size_t n = std::strlen(suf);
        if (low.size() > n && low.compare(low.size() - n, n, suf) == 0) {
            title = trimAscii(title.substr(0, title.size() - n));
            break;
        }
    }
    return title;
}

bool isUsableContextReasonerConfig(const AppConfig& cfg,
                                   std::string& outEp,
                                   std::string& outModel,
                                   std::string& outKey) {
    outEp.clear();
    outModel.clear();
    outKey.clear();
    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::Off) return false;
    if (prov == AiProvider::BuiltinLocal && trimAscii(cfg.ai.managedLlama.modelPath).empty()) return false;
    outEp = trimAscii(cfg.ai.effectivePrimaryEndpoint());
    outModel = trimAscii(cfg.ai.effectivePrimaryModel());
    outKey = trimAscii(cfg.ai.effectivePrimaryApiKey());
    return !outEp.empty() && !outModel.empty() && !isDedicatedMtModelName(outModel);
}

} // namespace

std::string neutralizeCaptionPromptTags(std::string s) {
    if (s.find('<') == std::string::npos) return s;
    static constexpr const char* kReservedTags[] = {
        "scene", "ctx", "draft", "text", "prior_context", "recent_speech", "window_context", "system"
    };
    for (size_t pos = 0; (pos = s.find('<', pos)) != std::string::npos; ) {
        const size_t gt = s.find('>', pos + 1);
        if (gt == std::string::npos || gt - pos > 24) { ++pos; continue; }
        size_t ns = pos + 1, ne = gt;
        while (ns < gt && (s[ns] == '/' || s[ns] == ' ')) ++ns;
        while (ne > ns && (s[ne - 1] == '/' || s[ne - 1] == ' ')) --ne;
        const std::string tagLow = toLowerAscii(s.substr(ns, ne - ns));
        bool reserved = false;
        for (const char* rt : kReservedTags) {
            if (tagLow == rt) { reserved = true; break; }
        }
        if (reserved) { s[pos] = '['; s[gt] = ']'; pos = gt + 1; }
        else { ++pos; }
    }
    return s;
}

std::string CaptionSessionContext::formatForTranslationSystemPrompt() const {
    if (topic.empty() && glossary.empty()) return {};
    const std::string cleanTopic = neutralizeCaptionPromptTags(topic);
    const std::string cleanGlossary = neutralizeCaptionPromptTags(glossary);
    std::string out = "<scene>\n";
    if (!cleanTopic.empty()) out += "Topic: " + cleanTopic + "\n";
    if (!cleanGlossary.empty()) out += "Glossary: " + cleanGlossary + "\n";
    out += "</scene>";
    return out;
}

std::string CaptionSessionContext::formatForAsrPrompt() const {
    if (!asrHints.empty()) {
        return packAsrHintItems(parseAsrHintItems(asrHints), kMaxAsrHintItems, kMaxAsrPromptBytes);
    }
    if (!glossary.empty()) {
        const auto gEntries = parseGlossaryEntries(glossary);
        std::vector<std::string> fallbackTerms;
        fallbackTerms.reserve(gEntries.size());
        for (const auto& ge : gEntries) {
            if (!ge.canonical.empty()) fallbackTerms.push_back(ge.canonical);
        }
        return packAsrHintItems(fallbackTerms, kMaxAsrHintItems, kMaxAsrPromptBytes);
    }
    return {}; // Never emit meta-language `topic` prose into ASR decoder prompts
}

CaptionFrameLumaSig computeFrameLumaSignature(const CapturedImage& img) {
    CaptionFrameLumaSig sig;
    if (!img.valid()) return sig;

    const int w = img.width, h = img.height;
    constexpr int kSubSamples = 8; // 8x8 = 64 samples/cell (9,216 reads total, <0.12ms on 4K)
    size_t blankDarkCells = 0, activeContentCells = 0;

    for (int gy = 0; gy < CaptionFrameLumaSig::kGridH; ++gy) {
        const int y0 = (gy * h) / CaptionFrameLumaSig::kGridH;
        const int cellH = std::max(1, ((gy + 1) * h) / CaptionFrameLumaSig::kGridH - y0);
        for (int gx = 0; gx < CaptionFrameLumaSig::kGridW; ++gx) {
            const int x0 = (gx * w) / CaptionFrameLumaSig::kGridW;
            const int cellW = std::max(1, ((gx + 1) * w) / CaptionFrameLumaSig::kGridW - x0);
            int sumLuma = 0, minLuma = 255, maxLuma = 0, brightSamples = 0;
            for (int iy = 0; iy < kSubSamples; ++iy) {
                const int sy = std::clamp(y0 + ((2 * iy + 1) * cellH) / (2 * kSubSamples), 0, h - 1);
                const uint8_t* row = img.bgra.data() + static_cast<size_t>(sy) * static_cast<size_t>(w) * 4u;
                for (int ix = 0; ix < kSubSamples; ++ix) {
                    const int sx = std::clamp(x0 + ((2 * ix + 1) * cellW) / (2 * kSubSamples), 0, w - 1);
                    const uint8_t* p = row + static_cast<size_t>(sx) * 4u;
                    const int luma = (114 * static_cast<int>(p[0]) + 587 * static_cast<int>(p[1]) +
                                      299 * static_cast<int>(p[2]) + 500) / 1000;
                    sumLuma += luma;
                    minLuma = std::min(minLuma, luma);
                    maxLuma = std::max(maxLuma, luma);
                    if (luma >= 28) ++brightSamples;
                }
            }
            const int avg = std::clamp(sumLuma / (kSubSamples * kSubSamples), 0, 255);
            sig.cells[static_cast<size_t>(gy * CaptionFrameLumaSig::kGridW + gx)] =
                static_cast<uint8_t>(std::clamp((avg * 3 + maxLuma + 2) / 4, 0, 255));
            if (avg <= 6 && maxLuma <= 24 && brightSamples == 0) ++blankDarkCells;
            if (maxLuma >= 38 && (maxLuma - minLuma >= 26 || avg >= 28)) ++activeContentCells;
        }
    }

    sig.valid = true;
    sig.mostlyBlack = (blankDarkCells * 100u >= CaptionFrameLumaSig::kCellCount * 94u) &&
                      (activeContentCells < 2);
    return sig;
}

float computeFrameLumaMad(const CaptionFrameLumaSig& a, const CaptionFrameLumaSig& b) {
    if (!a.valid || !b.valid) return 255.0f;
    int totalDiff = 0;
    for (size_t i = 0; i < CaptionFrameLumaSig::kCellCount; ++i) {
        totalDiff += std::abs(static_cast<int>(a.cells[i]) - static_cast<int>(b.cells[i]));
    }
    return static_cast<float>(totalDiff) / static_cast<float>(CaptionFrameLumaSig::kCellCount);
}

bool parseCaptionContextReply(const std::string& rawReply, CaptionSessionContext& outCtx) {
    outCtx = CaptionSessionContext{};
    std::string cleaned = ai_detail::stripThinkBlocks(rawReply);
    if (size_t openThink = cleaned.find("<think>"); openThink != std::string::npos) cleaned.erase(openThink);
    cleaned = trimAscii(cleaned);
    if (cleaned.empty()) return false;

    enum class Field { None, Topic, Glossary, Asr };
    Field cur = Field::None;
    std::string rawTopic, rawGlossary, rawAsr;

    for (size_t pos = 0; pos < cleaned.size(); ) {
        size_t eol = cleaned.find('\n', pos);
        if (eol == std::string::npos) eol = cleaned.size();
        std::string line = trimAscii(cleaned.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty()) continue;

        while (!line.empty() && (line.front() == '-' || line.front() == '*' || line.front() == ' ')) {
            line.erase(line.begin());
        }
        std::string tagCheck;
        tagCheck.reserve(line.size());
        for (char c : line) {
            if (c != '*' && c != '`') tagCheck.push_back(c);
        }
        tagCheck = trimAscii(tagCheck);

        if (asciiStartsWithIgnoreCase(tagCheck, "TOPIC:"))         { cur = Field::Topic;    rawTopic = trimAscii(tagCheck.substr(6)); }
        else if (asciiStartsWithIgnoreCase(tagCheck, "GLOSSARY:")) { cur = Field::Glossary; rawGlossary = trimAscii(tagCheck.substr(9)); }
        else if (asciiStartsWithIgnoreCase(tagCheck, "ASR:"))      { cur = Field::Asr;      rawAsr = trimAscii(tagCheck.substr(4)); }
        else if (cur == Field::Topic)    { if (!rawTopic.empty()) rawTopic.push_back(' '); rawTopic += tagCheck; }
        else if (cur == Field::Glossary) { if (!rawGlossary.empty()) rawGlossary += "; "; rawGlossary += tagCheck; }
        else if (cur == Field::Asr)      { if (!rawAsr.empty()) rawAsr += ", "; rawAsr += tagCheck; }
    }

    outCtx.topic = sanitizeTopicLine(std::move(rawTopic), kMaxTopicBytes);
    outCtx.glossary = packGlossaryEntries(parseGlossaryEntries(rawGlossary), kMaxGlossaryItems, kMaxGlossaryBytes);
    outCtx.asrHints = packAsrHintItems(parseAsrHintItems(rawAsr), kMaxAsrHintItems, kMaxAsrHintBytes);
    return !outCtx.topic.empty() || !outCtx.glossary.empty() || !outCtx.asrHints.empty();
}

CaptionSessionContext mergeCaptionContextTurn(const CaptionSessionContext& prevCtx,
                                              const CaptionSessionContext& incoming,
                                              bool hasScreenshot,
                                              bool windowSwitched) {
    if (prevCtx.empty() || windowSwitched || didTopicSwitchDomain(prevCtx.topic, incoming.topic)) {
        return incoming;
    }
    if (hasScreenshot && !incoming.glossary.empty() && !incoming.asrHints.empty()) return incoming;

    CaptionSessionContext merged;
    merged.topic = !incoming.topic.empty() ? incoming.topic : prevCtx.topic;

    auto curG = parseGlossaryEntries(incoming.glossary);
    const auto oldG = parseGlossaryEntries(prevCtx.glossary);
    std::unordered_set<std::string> seenG;
    for (const auto& e : curG) seenG.insert(e.dedupKey);
    for (const auto& e : oldG) {
        if (seenG.insert(e.dedupKey).second) curG.push_back(e);
    }
    merged.glossary = packGlossaryEntries(curG, kMaxGlossaryItems, kMaxGlossaryBytes);

    auto curA = parseAsrHintItems(incoming.asrHints);
    const auto oldA = parseAsrHintItems(prevCtx.asrHints);
    std::unordered_set<std::string> seenA;
    for (const auto& t : curA) seenA.insert(normalizeTermDedupKey(t));
    for (const auto& t : oldA) {
        if (seenA.insert(normalizeTermDedupKey(t)).second) curA.push_back(t);
    }
    merged.asrHints = packAsrHintItems(curA, kMaxAsrHintItems, kMaxAsrHintBytes);
    return merged;
}

std::string formatCaptionWindowContextLine(const ScreenContext& screenCtx) {
    if (isSelfOrShellWindowContext(screenCtx)) return {};
    const std::string proc = sanitizeTopicLine(screenCtx.processName, 48);
    const std::string title = sanitizeTopicLine(stripBrowserChromeFromTitle(screenCtx.windowTitle), 140);
    if (proc.empty() && title.empty()) return {};
    if (!proc.empty() && !title.empty()) return "App: " + proc + " | Window Title: " + title;
    return !title.empty() ? ("Window Title: " + title) : ("App: " + proc);
}

bool hasCaptionWindowTopicSwitched(const ScreenContext& prevCtx, const ScreenContext& curCtx) {
    if (isSelfOrShellWindowContext(prevCtx) || isSelfOrShellWindowContext(curCtx)) return false;
    const std::string prevProc = toLowerAscii(trimAscii(prevCtx.processName));
    const std::string curProc = toLowerAscii(trimAscii(curCtx.processName));
    if (!prevProc.empty() && !curProc.empty() && prevProc != curProc) return true;

    const std::string prevClean = stripBrowserChromeFromTitle(prevCtx.windowTitle);
    const std::string curClean = stripBrowserChromeFromTitle(curCtx.windowTitle);
    const std::string prevKey = normalizeTermDedupKey(prevClean);
    const std::string curKey = normalizeTermDedupKey(curClean);
    if (prevKey.size() < 4 || curKey.size() < 4 || prevKey == curKey) return false;
    const size_t prefixCheck = std::min<size_t>({ 12, prevKey.size(), curKey.size() });
    if (prefixCheck >= 6 && prevKey.compare(0, prefixCheck, curKey, 0, prefixCheck) == 0) return false;
    return didTopicSwitchDomain(prevClean, curClean);
}

void buildCaptionContextReasonerPrompts(const std::string& targetLang,
                                        const CaptionSessionContext& existingCtx,
                                        const std::string& recentDialogueBlock,
                                        bool hasScreenshot,
                                        std::string& outSystemPrompt,
                                        std::string& outUserText,
                                        const std::string& windowContextLine) {
    const std::string dest = targetLang.empty() ? "Simplified Chinese" : targetLang;
    outSystemPrompt =
        "You maintain a compact live-caption context & glossary card that improves FUTURE real-time speech "
        "recognition (ASR) and translation into " + dest + ".\n"
        "Rules:\n"
        "- If a screenshot or <window_context> is provided, focus STRICTLY on the primary video/game/stream/lecture/media "
        "being watched: identify the exact game/show/subject, HUD/character/player names, slides, code, chyrons, browser/media "
        "title, and small on-screen chat/sidebar text (viewers often spell the exact jargon/names being discussed!). Ignore generic "
        "browser/player suffixes (like \"- YouTube\" or \"- Chrome\") and NEVER mention HoverDict, translation overlays, subtitle UI, "
        "or unrelated desktop/editor windows in TOPIC or GLOSSARY.\n"
        "- Use the SPOKEN / ON-SCREEN LANGUAGE for glossary keys (e.g. Korean terms when UI/chat/speech is Korean, "
        "NOT generic English wiki names). Prioritize high-frequency domain shorthand, character/entity nicknames, "
        "esports/technical jargon, and likely ASR phonetic traps for this game/subject mapped to natural " + dest + ". "
        "Skip trivial identity mappings (like X=X) and never treat grammatical particles/inflections as ASR errors.\n"
        "- Critically audit <recent_speech> for phonetic ASR homophone errors! Live ASR frequently turns real domain "
        "jargon, character nicknames, everyday words, or loanwords into similar-sounding everyday words. If an out-of-place "
        "word clearly matches a REAL, verified term from this domain/game/subject, on-screen chat, or everyday context, "
        "record `canonical(ASR:misheard)=natural_" + dest + "`. However, NEVER invent fake brand, team, or entity names "
        "for garbled/unfamiliar syllables with no certain real-world match — omit uncertain garbled words completely from TOPIC, GLOSSARY, and ASR.\n"
        "- Accumulate useful context across turns. If the screenshot, <window_context>, or speech clearly switched to a completely "
        "different video or topic, REPLACE the stale topic and glossary cleanly.\n"
        "- Output STRICTLY these 3 compact plain-text lines (no Markdown, no commentary):\n"
        "TOPIC: <1 concise specific line including language, exact game/show/subject, and visible speaker/player>\n"
        "GLOSSARY: <up to 12 concise semicolon-separated mappings in the spoken language like term(ASR:misheard)=natural_" + dest + "; or none>\n"
        "ASR: <up to 12 comma-separated canonical proper nouns/jargon in the spoken language; or none>";

    outUserText.clear();
    if (!windowContextLine.empty()) {
        outUserText += "<window_context>\n" + neutralizeCaptionPromptTags(windowContextLine) + "\n</window_context>\n";
    }
    if (!existingCtx.empty()) {
        outUserText += "<prior_context>\n";
        if (!existingCtx.topic.empty()) outUserText += "TOPIC: " + neutralizeCaptionPromptTags(existingCtx.topic) + "\n";
        if (!existingCtx.glossary.empty()) outUserText += "GLOSSARY: " + neutralizeCaptionPromptTags(existingCtx.glossary) + "\n";
        if (!existingCtx.asrHints.empty()) outUserText += "ASR: " + neutralizeCaptionPromptTags(existingCtx.asrHints) + "\n";
        outUserText += "</prior_context>\n";
    }
    if (!recentDialogueBlock.empty()) {
        outUserText += "<recent_speech>\n" + neutralizeCaptionPromptTags(recentDialogueBlock) + "\n</recent_speech>\n";
    }
    if (hasScreenshot && recentDialogueBlock.empty()) {
        outUserText += "Analyze the attached screenshot (including any on-screen chat/HUD/text) to initialize the session context & glossary for upcoming live captions.";
    } else if (hasScreenshot) {
        outUserText += "Update the accumulated context & glossary using the attached screenshot and raw ASR speech.";
    } else {
        outUserText += "Audit the raw ASR speech for domain jargon & phonetic homophone errors, and update the accumulated context & glossary.";
    }
}

CaptionContextAccumulator::CaptionContextAccumulator() {
    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
}

CaptionContextAccumulator::~CaptionContextAccumulator() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        exit_ = true;
        active_ = false;
        if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void CaptionContextAccumulator::attach(IScreenCapture* capture, PrepareLocalLlmFn prepareLocalLlm,
                                       RecentDialogueFn getRecentDialogue, LocalBusyFn isLocalBusy,
                                       ContextUpdatedFn onContextUpdated) {
    std::lock_guard<std::mutex> lk(mu_);
    capture_ = capture;
    prepareLocalLlm_ = std::move(prepareLocalLlm);
    getRecentDialogue_ = std::move(getRecentDialogue);
    isLocalBusy_ = std::move(isLocalBusy);
    onContextUpdated_ = std::move(onContextUpdated);
}

void CaptionContextAccumulator::resetWarmupTrackingLocked(uint64_t now, bool clearCtx,
                                                          bool clearWinCtx, bool resetRetries) {
    sessionStartedMs_ = now;
    lastRefreshMs_ = lastWindowProbeMs_ = 0;
    visualWarmupAttempted_ = speechWarmupCompleted_ = deepWarmupCompleted_ = false;
    lastSentFrameSig_ = CaptionFrameLumaSig{};
    if (clearCtx) ctx_ = CaptionSessionContext{};
    if (clearWinCtx) lastWindowCtx_ = ScreenContext{};
    if (resetRetries) { retryNotBeforeMs_ = 0; consecutiveFailures_ = 0; }
}

void CaptionContextAccumulator::startSession(uint64_t sessionGen, const AppConfig& cfg, AudioCaptureSource source) {
    const uint64_t now = platform::monotonicMs();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
        cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
        sessionGen_ = sessionGen;
        cfgSnap_ = cfg;
        source_ = source;
        active_ = true;
        paused_ = false;
        pausedAtMs_ = lastSpeechMs_ = totalFinalizedSegments_ = segmentsAtLastRefresh_ = 0;
        resetWarmupTrackingLocked(now, true, true, true);
        if (!exit_ && !worker_.joinable()) worker_ = std::thread([this]() { workerLoop(); });
    }
    cv_.notify_one();
}

void CaptionContextAccumulator::stopSession(uint64_t newSessionGen) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        active_ = paused_ = false;
        sessionGen_ = newSessionGen;
        if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
        ctx_ = CaptionSessionContext{};
        lastSentFrameSig_ = CaptionFrameLumaSig{};
        lastWindowCtx_ = ScreenContext{};
    }
    cv_.notify_all();
}

void CaptionContextAccumulator::setPaused(bool paused) {
    const uint64_t now = platform::monotonicMs();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!active_ || paused_ == paused) return;
        paused_ = paused;
        if (paused) {
            pausedAtMs_ = now;
            if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
        } else {
            cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
            if (pausedAtMs_ != 0 && now >= pausedAtMs_ && (now - pausedAtMs_) >= policy_.resumeRefreshPauseMs) {
                resetWarmupTrackingLocked(now, false, false, true);
            }
            pausedAtMs_ = 0;
        }
    }
    cv_.notify_one();
}

void CaptionContextAccumulator::setSource(AudioCaptureSource source) {
    const uint64_t now = platform::monotonicMs();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (source_ == source) return;
        source_ = source;
        if (active_) {
            if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
            cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
            resetWarmupTrackingLocked(now, true, true, true);
            segmentsAtLastRefresh_ = totalFinalizedSegments_;
        }
    }
    cv_.notify_one();
}

void CaptionContextAccumulator::updateConfig(const AppConfig& cfg) {
    const uint64_t now = platform::monotonicMs();
    bool shouldWake = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const AppConfig& prev = cfgSnap_;
        const bool backendChanged =
            (prev.targetLanguage != cfg.targetLanguage) ||
            (prev.ai.effectiveProvider() != cfg.ai.effectiveProvider()) ||
            (trimAscii(prev.ai.effectivePrimaryEndpoint()) != trimAscii(cfg.ai.effectivePrimaryEndpoint())) ||
            (trimAscii(prev.ai.effectivePrimaryModel()) != trimAscii(cfg.ai.effectivePrimaryModel())) ||
            (trimAscii(prev.ai.effectivePrimaryApiKey()) != trimAscii(cfg.ai.effectivePrimaryApiKey())) ||
            (prev.ai.managedLlama.modelPath != cfg.ai.managedLlama.modelPath);
        const bool visionToggledOn = (!prev.ai.effectiveVisionEnabled() && cfg.ai.effectiveVisionEnabled());
        const bool posChanged = (prev.captionPosX != cfg.captionPosX || prev.captionPosY != cfg.captionPosY);

        cfgSnap_ = cfg;
        if (backendChanged) {
            retryNotBeforeMs_ = 0;
            consecutiveFailures_ = 0;
            if (active_) {
                if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
                cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
                resetWarmupTrackingLocked(now, true, false, true);
                segmentsAtLastRefresh_ = totalFinalizedSegments_;
                shouldWake = true;
            }
        } else if (visionToggledOn && active_) {
            visualWarmupAttempted_ = false;
            lastSentFrameSig_ = CaptionFrameLumaSig{};
            retryNotBeforeMs_ = 0;
            shouldWake = true;
        } else if (posChanged) {
            lastSentFrameSig_ = CaptionFrameLumaSig{};
        }
    }
    if (shouldWake) cv_.notify_one();
}

void CaptionContextAccumulator::clearContext() {
    const uint64_t now = platform::monotonicMs();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
        cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
        totalFinalizedSegments_ = segmentsAtLastRefresh_ = 0;
        resetWarmupTrackingLocked(now, true, true, true);
    }
    cv_.notify_one();
}

void CaptionContextAccumulator::notifyFinalizedSegment(uint64_t sessionGen) {
    const uint64_t now = platform::monotonicMs();
    bool shouldWake = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!active_ || paused_ || sessionGen != sessionGen_) return;
        if (lastSpeechMs_ != 0 && now >= lastSpeechMs_ && (now - lastSpeechMs_) >= policy_.idleResetGapMs) {
            resetWarmupTrackingLocked(now, true, true, false);
            segmentsAtLastRefresh_ = totalFinalizedSegments_;
        }
        lastSpeechMs_ = now;
        ++totalFinalizedSegments_;
        shouldWake = true;
    }
    if (shouldWake) cv_.notify_one();
}

CaptionSessionContext CaptionContextAccumulator::currentContext() const {
    std::lock_guard<std::mutex> lk(mu_);
    return ctx_;
}

void CaptionContextAccumulator::setPolicyForTests(const CaptionContextPolicy& policy) {
    { std::lock_guard<std::mutex> lk(mu_); policy_ = policy; }
    cv_.notify_one();
}

void CaptionContextAccumulator::setCaptureRectProviderForTests(std::function<RectI()> fn) {
    std::lock_guard<std::mutex> lk(mu_);
    testRectProvider_ = std::move(fn);
}

RectI CaptionContextAccumulator::resolveTargetMonitorRect(const AppConfig& cfg) const {
    std::function<RectI()> testRectFn;
    { std::lock_guard<std::mutex> lk(mu_); testRectFn = testRectProvider_; }
    if (testRectFn) return testRectFn();
    if (cfg.captionPosX > -99999 && cfg.captionPosY > -99999) {
        const auto disp = platform::getDisplayInfoAtPoint({ cfg.captionPosX + 40, cfg.captionPosY + 40 });
        if (!disp.monitorRect.empty()) return disp.monitorRect;
    }
    return platform::getCursorDisplayInfo().monitorRect;
}

bool CaptionContextAccumulator::captureSceneAndSignature(const AppConfig& cfg, bool isLocal, bool encodeJpeg,
                                                         const CaptionContextPolicy& pol,
                                                         CaptionFrameLumaSig& inOutLastSig,
                                                         std::vector<uint8_t>& outJpeg,
                                                         ScreenContext& outScreenCtx, float& outMad) const {
    outJpeg.clear();
    outScreenCtx = ScreenContext{};
    outMad = 255.0f;
    IScreenCapture* cap = nullptr;
    { std::lock_guard<std::mutex> lk(mu_); cap = capture_; }
    if (!cap) return false;
    const RectI monRect = resolveTargetMonitorRect(cfg);
    if (monRect.empty()) return false;

    CapturedImage img;
    if (!cap->captureSceneExcludingOverlays(monRect, img, !cfg.captionTransparent) || !img.valid()) return false;
    if (!isSelfOrShellWindowContext(img.context)) outScreenCtx = img.context;
    if (!encodeJpeg) return false;

    const CaptionFrameLumaSig sig = computeFrameLumaSignature(img);
    if (!sig.valid || sig.mostlyBlack) return false;
    if (inOutLastSig.valid) {
        outMad = computeFrameLumaMad(sig, inOutLastSig);
        if (outMad < pol.staticFrameMadThreshold) return false;
    }
    const int maxW = isLocal ? pol.localMaxImgW : pol.cloudMaxImgW;
    const int maxH = isLocal ? pol.localMaxImgH : pol.cloudMaxImgH;
    const int jpegQ = isLocal ? pol.localJpegQuality : pol.cloudJpegQuality;
    if (!IScreenCapture::encodeRegionJpeg(img, outJpeg, maxW, maxH, jpegQ) || outJpeg.empty()) {
        outJpeg.clear();
        return false;
    }
    inOutLastSig = sig;
    return true;
}

void CaptionContextAccumulator::workerLoop() {
    platform::ScopedThreadInit comInit(/*comMta=*/true);
    platform::setCurrentThreadLowPriority();

    while (true) {
        RefreshReason reason = RefreshReason::None;
        uint64_t gen = 0, segsSnapshot = 0;
        AppConfig cfg;
        AudioCaptureSource src = AudioCaptureSource::System;
        CaptionContextPolicy pol;
        CaptionSessionContext prevCtx;
        CaptionFrameLumaSig lastSig;
        ScreenContext prevWinCtx;
        std::shared_ptr<std::atomic<bool>> cancel;
        PrepareLocalLlmFn prepLocal;
        RecentDialogueFn getDialogue;
        LocalBusyFn isLocalBusy;
        ContextUpdatedFn onUpdated;
        std::string ep, model, apiKey;

        {
            std::unique_lock<std::mutex> lk(mu_);
            while (true) {
                if (exit_) return;
                if (!active_ || paused_ || !isUsableContextReasonerConfig(cfgSnap_, ep, model, apiKey)) {
                    cv_.wait(lk);
                    continue;
                }

                const uint64_t now = platform::monotonicMs();
                const bool isLocal = ai_detail::isLocalEndpointUrl(ep);
                const bool hasCapture = (source_ != AudioCaptureSource::Microphone) && (capture_ != nullptr);
                const bool canVision = hasCapture && cfgSnap_.ai.effectiveVisionEnabled() &&
                                       endpointModelSupportsVision(ep, model);

                uint64_t waitMs = 60000ULL;
                if (retryNotBeforeMs_ > now) {
                    waitMs = retryNotBeforeMs_ - now;
                } else {
                    const uint64_t newSegs = (totalFinalizedSegments_ >= segmentsAtLastRefresh_)
                        ? (totalFinalizedSegments_ - segmentsAtLastRefresh_) : 0;

                    if (!visualWarmupAttempted_ && canVision) {
                        const uint64_t due = sessionStartedMs_ + policy_.startupWarmupDelayMs;
                        if (now >= due) reason = RefreshReason::VisualWarmup;
                        else waitMs = std::min(waitMs, due - now);
                    }
                    if (reason == RefreshReason::None && !speechWarmupCompleted_ &&
                        totalFinalizedSegments_ >= policy_.speechWarmupMinSegments) {
                        const uint64_t due = (lastRefreshMs_ > 0)
                            ? (lastRefreshMs_ + policy_.speechWarmupMinGapMs) : sessionStartedMs_;
                        if (now >= due) reason = RefreshReason::SpeechWarmup;
                        else waitMs = std::min(waitMs, due - now);
                    }
                    if (reason == RefreshReason::None && speechWarmupCompleted_ && !deepWarmupCompleted_ &&
                        totalFinalizedSegments_ >= policy_.deepWarmupMinSegments && newSegs >= 2) {
                        const uint64_t due = lastRefreshMs_ + policy_.deepWarmupMinGapMs;
                        if (now >= due) reason = RefreshReason::DeepWarmup;
                        else waitMs = std::min(waitMs, due - now);
                    }
                    if (reason == RefreshReason::None && speechWarmupCompleted_ &&
                        newSegs >= policy_.steadyMinNewSegments) {
                        const uint64_t due = lastRefreshMs_ +
                            (isLocal ? policy_.steadyIntervalLocalMs : policy_.steadyIntervalCloudMs);
                        if (now >= due) reason = RefreshReason::PeriodicRefresh;
                        else waitMs = std::min(waitMs, due - now);
                    }
                    if (reason == RefreshReason::None && hasCapture && speechWarmupCompleted_ &&
                        newSegs >= 1 && policy_.windowSwitchProbeMs > 0) {
                        const uint64_t due = std::max(lastRefreshMs_, lastWindowProbeMs_) + policy_.windowSwitchProbeMs;
                        if (now >= due) reason = RefreshReason::WindowSwitchProbe;
                        else waitMs = std::min(waitMs, due - now);
                    }
                }

                if (reason != RefreshReason::None) {
                    gen = sessionGen_; segsSnapshot = totalFinalizedSegments_;
                    cfg = cfgSnap_; src = source_; pol = policy_;
                    prevCtx = ctx_; lastSig = lastSentFrameSig_; prevWinCtx = lastWindowCtx_;
                    cancel = cancelFlag_; prepLocal = prepareLocalLlm_;
                    getDialogue = getRecentDialogue_; isLocalBusy = isLocalBusy_; onUpdated = onContextUpdated_;
                    break;
                }
                cv_.wait_for(lk, std::chrono::milliseconds(std::min<uint64_t>(waitMs, 5000ULL)));
            }
        }

        if (!cancel || cancel->load(std::memory_order_acquire)) continue;
        const bool isLocal = ai_detail::isLocalEndpointUrl(ep);
        if (isLocal && isLocalBusy && isLocalBusy()) {
            std::lock_guard<std::mutex> lk(mu_);
            if (gen == sessionGen_) retryNotBeforeMs_ = platform::monotonicMs() + pol.localBusyDeferMs;
            continue;
        }

        std::shared_ptr<void> localGuard;
        if (cfg.ai.effectiveProvider() == AiProvider::BuiltinLocal && prepLocal) {
            std::string wakeErr;
            if (!prepLocal(cfg, cancel.get(), localGuard, wakeErr)) {
                std::lock_guard<std::mutex> lk(mu_);
                if (gen == sessionGen_) retryNotBeforeMs_ = platform::monotonicMs() + 10000ULL;
                continue;
            }
        }
        if (cancel->load(std::memory_order_acquire)) continue;

        const bool canCaptureWindowOrScene = (src != AudioCaptureSource::Microphone);
        const bool allowScreenshot = canCaptureWindowOrScene && cfg.ai.effectiveVisionEnabled() &&
                                     endpointModelSupportsVision(ep, model);
        std::vector<uint8_t> jpeg;
        ScreenContext curWinCtx;
        float frameMad = 255.0f;
        CaptionFrameLumaSig candidateSig = lastSig;
        const bool deferProbeJpeg = (reason == RefreshReason::WindowSwitchProbe);
        bool hasScreenshot = false;
        if (deferProbeJpeg && canCaptureWindowOrScene) {
            bool probedMeta = false;
            IScreenCapture* capPtr = nullptr;
            { std::lock_guard<std::mutex> lk(mu_); capPtr = capture_; }
            if (capPtr) {
                const RectI monRect = resolveTargetMonitorRect(cfg);
                ScreenContext probed;
                if (!monRect.empty() && capPtr->querySceneWindowContextExcludingOverlays(monRect, probed)) {
                    probedMeta = true;
                    if (!isSelfOrShellWindowContext(probed)) curWinCtx = std::move(probed);
                }
            }
            if (!probedMeta) {
                captureSceneAndSignature(cfg, isLocal, /*encodeJpeg=*/false, pol, candidateSig, jpeg, curWinCtx, frameMad);
            }
        } else if (canCaptureWindowOrScene) {
            hasScreenshot = captureSceneAndSignature(
                cfg, isLocal, /*encodeJpeg=*/allowScreenshot, pol, candidateSig, jpeg, curWinCtx, frameMad);
        }

        const bool windowSwitched = hasCaptionWindowTopicSwitched(prevWinCtx, curWinCtx);
        if (deferProbeJpeg) {
            if (!windowSwitched) {
                std::lock_guard<std::mutex> lk(mu_);
                if (gen == sessionGen_) {
                    lastWindowProbeMs_ = platform::monotonicMs();
                    if (!isSelfOrShellWindowContext(curWinCtx)) lastWindowCtx_ = curWinCtx;
                }
                continue;
            }
            if (allowScreenshot) {
                hasScreenshot = captureSceneAndSignature(
                    cfg, isLocal, /*encodeJpeg=*/true, pol, candidateSig, jpeg, curWinCtx, frameMad);
            }
        }

        const std::string windowContextLine = formatCaptionWindowContextLine(
            !isSelfOrShellWindowContext(curWinCtx) ? curWinCtx : prevWinCtx);
        const std::string recentDialogue = getDialogue ? trimAscii(getDialogue()) : std::string{};
        if (!hasScreenshot && recentDialogue.empty() && windowContextLine.empty()) {
            std::lock_guard<std::mutex> lk(mu_);
            if (gen == sessionGen_) {
                if (reason == RefreshReason::VisualWarmup) visualWarmupAttempted_ = true;
                retryNotBeforeMs_ = platform::monotonicMs() + 1500ULL;
            }
            continue;
        }
        if (cancel->load(std::memory_order_acquire)) continue;

        ai_detail::ChatCallRequest req;
        req.endpoint = ep; req.model = model; req.apiKey = apiKey;
        req.maxTokens = isLocal ? 260 : 512; req.timeoutMs = 12000;
        req.cancelFlag = cancel.get(); req.schema = ai_detail::AiJsonSchemaKind::None;
        req.allowLocalTransientRetry = false; req.preferLowThinking = !isLocal;
        req.allowHedge = false;
        if (hasScreenshot) { req.jpegImage = &jpeg; req.imageDetail = isLocal ? "low" : "medium"; }
        buildCaptionContextReasonerPrompts(cfg.targetLanguage, windowSwitched ? CaptionSessionContext{} : prevCtx,
                                           recentDialogue, hasScreenshot, req.systemPrompt, req.userText, windowContextLine);

        const uint64_t t0 = platform::monotonicMs();
        ai_detail::ChatCallResponse resp = ai_detail::executeChatCompletion(req);
        const uint64_t elapsedMs = platform::monotonicMs() - t0;
        if (cancel->load(std::memory_order_acquire)) continue;

        CaptionSessionContext parsed;
        const bool parsedOk = resp.ok && parseCaptionContextReply(resp.assistantText, parsed);

        CaptionSessionContext published;
        bool shouldNotify = false;
        const uint64_t nowDone = platform::monotonicMs();
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!active_ || paused_ || gen != sessionGen_) continue;

            if (reason == RefreshReason::VisualWarmup) visualWarmupAttempted_ = true;
            lastWindowProbeMs_ = nowDone;

            if (parsedOk) {
                CaptionSessionContext merged = mergeCaptionContextTurn(ctx_, parsed, hasScreenshot, windowSwitched);
                merged.revision = ctx_.revision + 1;
                merged.updatedAtMs = nowDone;
                ctx_ = merged;
                published = merged;
                shouldNotify = true;
                lastRefreshMs_ = nowDone;
                segmentsAtLastRefresh_ = segsSnapshot;
                consecutiveFailures_ = 0;
                retryNotBeforeMs_ = 0;
                if (hasScreenshot) lastSentFrameSig_ = candidateSig;
                if (!isSelfOrShellWindowContext(curWinCtx)) lastWindowCtx_ = curWinCtx;
                if (reason != RefreshReason::VisualWarmup) speechWarmupCompleted_ = true;
                if (reason == RefreshReason::DeepWarmup || reason == RefreshReason::PeriodicRefresh ||
                    reason == RefreshReason::WindowSwitchProbe) {
                    deepWarmupCompleted_ = true;
                }
                const char* tag = (reason == RefreshReason::VisualWarmup)      ? "visual-warmup"
                                : (reason == RefreshReason::SpeechWarmup)      ? "speech-warmup"
                                : (reason == RefreshReason::DeepWarmup)        ? "deep-warmup"
                                : (reason == RefreshReason::WindowSwitchProbe) ? "window-switch" : "periodic";
                logInfo(std::string("LiveCaption [Context ") + tag + (hasScreenshot ? " +img" : " text") +
                        " rev=" + std::to_string(merged.revision) + "] " + std::to_string(elapsedMs) + "ms" +
                        (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")) +
                        " topic=\"" + merged.topic + "\"" +
                        (merged.glossary.empty() ? "" : (" glossary=\"" + merged.glossary + "\"")));
            } else {
                ++consecutiveFailures_;
                const uint64_t backoffMs = std::min<uint64_t>(
                    180000ULL, 15000ULL << std::min(consecutiveFailures_ - 1, 4));
                retryNotBeforeMs_ = nowDone + backoffMs;
                if (!resp.error.empty() && resp.error != "Cancelled") {
                    logWarn("LiveCaption [Context] refresh failed in " + std::to_string(elapsedMs) +
                            "ms (retry in " + std::to_string(backoffMs / 1000ULL) + "s): " + resp.error);
                }
            }
        }

        if (shouldNotify && onUpdated) onUpdated(gen, published);
    }
}

} // namespace hoverdict
