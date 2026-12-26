#include "caption/caption_stream_align.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_translator.h"
#include "caption/realtime_caption_session.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace hoverdict {

namespace {

struct LatinWordStats { int totalWords = 0, nonAcronymWords = 0, diacriticWords = 0; };

LatinWordStats analyzeLatinWordsUtf8(const std::string& text) {
    LatinWordStats st;
    size_t i = 0;
    int len = 0;
    bool allUpper = true, hasDiacritic = false;
    auto flush = [&]() {
        if (len >= 2) {
            ++st.totalWords;
            if (hasDiacritic) ++st.diacriticWords;
            if (!allUpper || hasDiacritic || len >= 6) ++st.nonAcronymWords;
        }
        len = 0; allUpper = true; hasDiacritic = false;
    };
    while (i < text.size()) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if (cp >= 'A' && cp <= 'Z') { ++len; }
        else if (cp >= 'a' && cp <= 'z') { ++len; allUpper = false; }
        else if (cp >= 0x00C0u && cp <= 0x024Fu && isUnicodeLetterCp(cp)) { ++len; hasDiacritic = true; allUpper = false; }
        else { flush(); }
    }
    flush();
    return st;
}

bool isKnownLatinTargetLanguageName(const std::string& low) {
    static constexpr const char* kLatinTargets[] = {
        "english", "spanish", "french", "german", "portuguese", "italian",
        "turkish", "dutch", "polish", "swedish", "vietnamese", "indonesian", "malay"
    };
    for (const char* name : kLatinTargets) {
        if (low.find(name) != std::string::npos) return true;
    }
    return isLatinLanguageCode(low);
}

bool isClosingQuoteOrBracketCp(uint32_t cp) {
    return cp == '"' || cp == '\'' || cp == ')' || cp == ']' ||
           cp == 0x201Du || cp == 0x2019u || cp == 0x00BBu ||
           cp == 0x300Du || cp == 0x300Fu || cp == 0xFF09u ||
           cp == 0x3011u || cp == 0x300Bu;
}

bool isNonSentenceDot(const std::string& s, size_t dotPos) {
    if (dotPos > 0 && dotPos + 1 < s.size() &&
        s[dotPos - 1] >= '0' && s[dotPos - 1] <= '9' &&
        s[dotPos + 1] >= '0' && s[dotPos + 1] <= '9') {
        return true;
    }
    if ((dotPos >= 1 && s[dotPos - 1] == '.') ||
        (dotPos + 1 < s.size() && s[dotPos + 1] == '.')) {
        return true;
    }
    return false;
}

bool isShortBrandOrProperToken(const std::string& s) {
    // Allow a single ASCII brand/acronym token (optionally with a numeric version like "Python 3.12")
    // that legitimately stays verbatim in non-Latin translations, without exempting multi-word phrases ("Hello world").
    int totalWords = 0;
    int alphaWords = 0;
    bool hasUpperOrDigit = false;
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c0 = static_cast<unsigned char>(s[i]);
        if (c0 >= 0x80u) return false;
        if (c0 == ' ' || c0 == '\t') { ++i; continue; }
        ++totalWords;
        bool wordHasAlpha = false;
        while (i < s.size()) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c >= 0x80u) return false;
            if (c == ' ' || c == '\t') break;
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) wordHasAlpha = true;
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) hasUpperOrDigit = true;
            ++i;
        }
        if (wordHasAlpha) ++alphaWords;
    }
    return alphaWords <= 1 && totalWords >= 1 && totalWords <= 2 && hasUpperOrDigit && s.size() <= 20u;
}

bool hasSimplifiedOnlyHanUtf8(const std::string& text) {
    // High-frequency Simplified-only Han codepoints used strictly to avoid skipping Simplified -> Traditional conversion.
    for (size_t i = 0; i < text.size(); ) {
        switch (decodeUtf8Codepoint(text, i)) {
            case 0x8FD9u: case 0x4EECu: case 0x4E2Au: case 0x6765u: case 0x8BF4u: case 0x65F6u:
            case 0x4F1Au: case 0x5BF9u: case 0x6CA1u: case 0x8FD8u: case 0x8FC7u: case 0x8FDBu:
            case 0x53D1u: case 0x73B0u: case 0x5B9Eu: case 0x7ECFu: case 0x4E1Cu: case 0x8F66u:
            case 0x4E66u: case 0x957Fu: case 0x95E8u: case 0x95EEu: case 0x95F4u: case 0x542Cu:
            case 0x89C1u: case 0x89C2u: case 0x6B22u: case 0x4E70u: case 0x5356u: case 0x8BFBu:
            case 0x5199u: case 0x8BA4u: case 0x8BC6u: case 0x8BEDu: case 0x8BDDu: case 0x8BE5u:
            case 0x8BF7u: case 0x8BA9u: case 0x7ED9u: case 0x7EDFu: case 0x7EE7u: case 0x7EEDu:
            case 0x4ECEu: case 0x4E3Au: case 0x56FDu: case 0x5B66u: case 0x89C9u: case 0x7535u: return true;
            default: break;
        }
    }
    return false;
}

bool hasNonRussianCyrillicUtf8(const std::string& text) {
    for (size_t i = 0; i < text.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if (cp == 0x0404u || cp == 0x0406u || cp == 0x0407u || cp == 0x040Eu || cp == 0x0454u ||
            cp == 0x0456u || cp == 0x0457u || cp == 0x045Eu || cp == 0x0490u || cp == 0x0491u) return true;
    }
    return false;
}

bool hasNonArabicPersianUrduUtf8(const std::string& text) {
    for (size_t i = 0; i < text.size(); ) {
        switch (decodeUtf8Codepoint(text, i)) {
            case 0x0679u: case 0x067Eu: case 0x0686u: case 0x0688u: case 0x0691u: case 0x0698u:
            case 0x06A9u: case 0x06AFu: case 0x06BAu: case 0x06C1u: case 0x06CCu: case 0x06D2u: return true;
            default: break;
        }
    }
    return false;
}

struct LatinLanguageSignals {
    int wordCount = 0, enPoints = 0, enExclusiveHits = 0, nonEnVetoHits = 0;
    int esPoints = 0, frPoints = 0, dePoints = 0, ptPoints = 0, itPoints = 0, trPoints = 0;
    bool hasInvPunct = false, hasEnye = false, hasEszett = false;
    bool hasTurkishGlyph = false, hasPortNasal = false, hasFrenchOe = false;
};

LatinLanguageSignals analyzeLatinLanguageSignals(const std::string& text) {
    static const std::unordered_set<std::string> kEnExclusive = {
        "the", "this", "that", "these", "those", "with", "from", "have", "having", "they", "them", "their", "theirs",
        "there", "here", "where", "what", "when", "which", "who", "whom", "whose", "why", "how", "you", "your", "yours",
        "our", "ours", "about", "because", "without", "between", "through", "before", "after", "during", "while", "until",
        "since", "though", "although", "whether", "should", "would", "could", "might", "really", "actually", "probably",
        "already", "always", "never", "something", "anything", "nothing", "everything", "someone", "anyone", "everyone",
        "people", "think", "know", "going", "doing", "getting", "working", "looking", "talking", "trying", "saying",
        "making", "using", "hello", "welcome", "thanks", "thank", "please", "sorry", "yeah", "okay", "today", "and",
        "but", "not", "are", "were", "been", "does", "did", "into", "only", "just", "very", "also", "even", "both",
        "each", "every", "other", "another", "such", "some", "many", "much", "most", "more", "than", "then"
    };
    static const std::unordered_set<std::string> kEsWords = {
        "pero", "esto", "esta", "este", "estos", "estas", "eso", "esa", "muy", "cuando", "donde", "porque", "hola",
        "gracias", "buenos", "buenas", "bueno", "vale", "claro", "mira", "bien", "nada", "ahora", "siempre", "nunca",
        "entonces", "poco", "mucho", "mejor", "vamos", "estoy", "estan", "esta\xCC\x81", "est\xC3\xA1", "est\xC3\xA1n",
        "tambi\xC3\xA9n", "nosotros", "ustedes", "tiene", "tienen", "hacer", "puede", "hasta", "desde", "para", "como",
        "todo", "todos", "qu\xC3\xA9", "c\xC3\xB3mo", "d\xC3\xB3nde", "cu\xC3\xA1ndo", "m\xC3\xA1s"
    };
    static const std::unordered_set<std::string> kFrWords = {
        "dans", "avec", "pour", "mais", "tout", "tous", "cette", "sont", "nous", "vous", "leur", "leurs", "aussi",
        "faire", "bonjour", "merci", "beaucoup", "alors", "donc", "toujours", "tr\xC3\xA8s", "m\xC3\xAAme", "\xC3\xAAtre",
        "avoir", "voil\xC3\xA0", "d\xC3\xA9j\xC3\xA0", "apr\xC3\xA8s", "avant", "comment", "pourquoi", "quand"
    };
    static const std::unordered_set<std::string> kDeWords = {
        "und", "ich", "nicht", "ist", "sind", "wir", "sie", "mir", "mich", "dich", "dir", "ein", "eine", "einer",
        "einem", "einen", "der", "das", "dem", "des", "auf", "von", "aus", "nach", "bei", "noch", "schon", "auch",
        "aber", "oder", "wenn", "weil", "dass", "wird", "werden", "haben", "kann", "jetzt", "heute", "hier", "hallo",
        "guten", "danke", "bitte", "f\xC3\xBCr", "\xC3\xBC" "ber", "k\xC3\xB6nnen", "m\xC3\xBCssen", "zum", "zur", "vom", "beim"
    };
    static const std::unordered_set<std::string> kPtWords = {
        "n\xC3\xA3o", "nao", "voc\xC3\xAA", "voce", "voc\xC3\xAAs", "muito", "isso", "est\xC3\xA3o", "s\xC3\xA3o",
        "fazer", "obrigado", "obrigada", "tamb\xC3\xA9m", "ent\xC3\xA3o", "agora", "ainda", "nosso", "nossa",
        "uma", "umas", "seu", "sua", "seus", "suas"
    };
    static const std::unordered_set<std::string> kItWords = {
        "della", "delle", "degli", "dello", "nella", "nelle", "negli", "questo", "questa", "questi", "queste",
        "quello", "quella", "sono", "hanno", "molto", "anche", "perch\xC3\xA9", "allora", "ancora", "sempre",
        "ciao", "grazie", "buongiorno", "abbiamo", "essere", "gli", "nel", "sul", "dal"
    };
    static const std::unordered_set<std::string> kTrWords = {
        "bir", "i\xC3\xA7in", "de\xC4\x9Fil", "\xC3\xA7ok", "daha", "gibi", "kadar", "sonra", "\xC3\xB6nce",
        "fakat", "\xC3\xA7\xC3\xBCnk\xC3\xBC", "onlar", "yok", "evet", "hay\xC4\xB1r", "merhaba",
        "te\xC5\x9F" "ekk\xC3\xBCrler", "ile"
    };
    static const std::unordered_set<std::string> kOtherNonEn = {
        "que", "che", "el", "los", "las", "una", "uno", "une", "les", "des", "aux", "je", "tu", "ils", "elles",
        "niet", "het", "een", "voor", "naar", "maar", "tidak", "untuk", "dengan", "dari", "saya", "anda"
    };
    static const std::unordered_set<std::string> kShortCaseSensitiveNonEn = {
        "de", "en", "es", "le", "ce", "se", "ne", "il", "por", "ve", "bu", "du"
    };

    LatinLanguageSignals sig;
    std::string tok;
    int tokLetters = 0;
    bool tokAllUpper = true;
    auto endsWith = [](const std::string& s, const char* suf) {
        const size_t n = std::strlen(suf);
        return s.size() > n && s.compare(s.size() - n, n, suf) == 0;
    };
    auto flushToken = [&]() {
        while (!tok.empty() && tok.front() == '\'') tok.erase(tok.begin());
        while (!tok.empty() && tok.back() == '\'') tok.pop_back();
        if (tokLetters >= 1 && !tok.empty()) {
            ++sig.wordCount;
            const bool enContraction =
                endsWith(tok, "n't") || endsWith(tok, "'re") || endsWith(tok, "'ve") || endsWith(tok, "'ll") ||
                tok == "i'm" || tok == "it's" || tok == "that's" || tok == "there's" || tok == "here's" ||
                tok == "what's" || tok == "who's" || tok == "how's" || tok == "let's" || tok == "he's" || tok == "she's";
            const bool frProclitic =
                tok.rfind("c'", 0) == 0 || tok.rfind("j'", 0) == 0 || tok.rfind("n'", 0) == 0 ||
                tok.rfind("qu'", 0) == 0 || tok == "d'un" || tok == "d'une" || tok == "l'on" || tok == "s'il";
            if (enContraction) { sig.enPoints += 2; ++sig.enExclusiveHits; }
            else if (frProclitic) { sig.frPoints += 2; ++sig.nonEnVetoHits; }
            else if (kEnExclusive.find(tok) != kEnExclusive.end()) { ++sig.enPoints; ++sig.enExclusiveHits; }
            else {
                bool anyForeign = false;
                if (kEsWords.find(tok) != kEsWords.end()) { ++sig.esPoints; anyForeign = true; }
                if (kFrWords.find(tok) != kFrWords.end()) { ++sig.frPoints; anyForeign = true; }
                if (kDeWords.find(tok) != kDeWords.end()) { ++sig.dePoints; anyForeign = true; }
                if (kPtWords.find(tok) != kPtWords.end()) { ++sig.ptPoints; anyForeign = true; }
                if (kItWords.find(tok) != kItWords.end()) { ++sig.itPoints; anyForeign = true; }
                if (kTrWords.find(tok) != kTrWords.end()) { ++sig.trPoints; anyForeign = true; }
                if (kOtherNonEn.find(tok) != kOtherNonEn.end() && !(tokAllUpper && tok.size() <= 3u)) anyForeign = true;
                if (!tokAllUpper && kShortCaseSensitiveNonEn.find(tok) != kShortCaseSensitiveNonEn.end()) anyForeign = true;
                if (anyForeign) ++sig.nonEnVetoHits;
            }
        }
        tok.clear(); tokLetters = 0; tokAllUpper = true;
    };

    for (size_t i = 0; i < text.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if (cp == 0x00BFu || cp == 0x00A1u) sig.hasInvPunct = true;
        else if (cp == 0x00F1u || cp == 0x00D1u) sig.hasEnye = true;
        else if (cp == 0x00DFu || cp == 0x1E9Eu) sig.hasEszett = true;
        else if (cp == 0x011Fu || cp == 0x011Eu || cp == 0x015Fu || cp == 0x015Eu || cp == 0x0131u || cp == 0x0130u) sig.hasTurkishGlyph = true;
        else if (cp == 0x00E3u || cp == 0x00C3u || cp == 0x00F5u || cp == 0x00D5u) sig.hasPortNasal = true;
        else if (cp == 0x0153u || cp == 0x0152u) sig.hasFrenchOe = true;

        if (cp >= 'A' && cp <= 'Z') { tok.push_back(static_cast<char>(cp - 'A' + 'a')); ++tokLetters; }
        else if (cp >= 'a' && cp <= 'z') { tok.push_back(static_cast<char>(cp)); ++tokLetters; tokAllUpper = false; }
        else if (cp >= 0x00C0u && cp <= 0x024Fu && isUnicodeLetterCp(cp)) {
            if (cp == 0x0130u) tok.push_back('i');
            else { encodeUtf8Codepoint(toLowerCodepoint(cp), tok); tokAllUpper = false; }
            ++tokLetters;
        } else if ((cp == '\'' || cp == 0x2019u) && !tok.empty()) tok.push_back('\'');
        else flushToken();
    }
    flushToken();
    return sig;
}

bool hasIncompatibleLatinForeignSignal(const std::string& lowTarget, const LatinWordStats& lat, const LatinLanguageSignals& sig) {
    if (lowTarget.find("english") != std::string::npos || lowTarget == "en" || lowTarget.rfind("en-", 0) == 0) {
        return lat.diacriticWords > 0 || sig.hasInvPunct || sig.nonEnVetoHits > 0;
    }
    if (sig.enExclusiveHits > 0) return true;
    if (lowTarget.find("turkish") != std::string::npos || lowTarget == "tr") return sig.hasInvPunct || sig.hasEszett || sig.hasEnye || sig.hasPortNasal || sig.hasFrenchOe;
    if (lowTarget.find("german") != std::string::npos || lowTarget == "de") return sig.hasInvPunct || sig.hasEnye || sig.hasTurkishGlyph || sig.hasPortNasal || sig.hasFrenchOe;
    if (lowTarget.find("spanish") != std::string::npos || lowTarget == "es") return sig.hasEszett || sig.hasTurkishGlyph || sig.hasPortNasal || sig.hasFrenchOe;
    if (lowTarget.find("french") != std::string::npos || lowTarget == "fr") return sig.hasInvPunct || sig.hasEszett || sig.hasEnye || sig.hasTurkishGlyph || sig.hasPortNasal;
    if (lowTarget.find("portuguese") != std::string::npos || lowTarget == "pt") return sig.hasInvPunct || sig.hasEszett || sig.hasEnye || sig.hasTurkishGlyph || sig.hasFrenchOe;
    if (lowTarget.find("italian") != std::string::npos || lowTarget == "it") return sig.hasInvPunct || sig.hasEszett || sig.hasEnye || sig.hasTurkishGlyph || sig.hasPortNasal || sig.hasFrenchOe;
    return false;
}

} // namespace

std::string normalizeCaptionCompareKey(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const uint32_t cp = decodeUtf8Codepoint(s, i);
        if (cp >= 'A' && cp <= 'Z') {
            out.push_back(static_cast<char>(cp - 'A' + 'a'));
        } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            out.push_back(static_cast<char>(cp));
        } else if (cp >= 0x0080u && isUnicodeLetterCp(cp)) {
            encodeUtf8Codepoint(toLowerCodepoint(cp), out);
        }
    }
    return out;
}

bool hasCaptionSpokenToken(const std::string& s) {
    return !normalizeCaptionCompareKey(s).empty();
}

bool isUnspacedCjkUtf8(const std::string& s) {
    const ScriptCounts sc = countScriptsUtf8(s);
    const int unspaced = sc.cjk + sc.kana;
    if (unspaced == 0) return false;
    const int spaced = sc.total() - unspaced;
    return unspaced * 2 >= spaced;
}

std::vector<std::string> splitCaptionSentences(const std::string& text) {
    const std::string t = trimAscii(text);
    if (t.empty()) return {};
    std::vector<std::string> out;
    size_t segStart = 0;
    size_t i = 0;
    while (i < t.size()) {
        const size_t charPos = i;
        const uint32_t cp = decodeUtf8Codepoint(t, i);
        bool isSplit = false;
        size_t pieceEnd = i;
        if (cp == '\n' || cp == '\r') {
            pieceEnd = charPos;
            isSplit = true;
        } else if (cp == '.' || cp == '?' || cp == '!') {
            if (cp == '.' && isNonSentenceDot(t, charPos)) continue;
            while (i < t.size()) {
                size_t peek = i;
                const uint32_t ncp = decodeUtf8Codepoint(t, peek);
                if (ncp == '!' || ncp == '?' || isClosingQuoteOrBracketCp(ncp)) {
                    i = peek;
                } else {
                    break;
                }
            }
            pieceEnd = i;
            if (i >= t.size() || t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r') {
                isSplit = true;
            } else {
                size_t peek = i;
                const uint32_t nextCp = decodeUtf8Codepoint(t, peek);
                if (isCjkIdeographCp(nextCp) || isKanaCp(nextCp) || isHangulCp(nextCp)) {
                    isSplit = true;
                }
            }
        } else if (cp == 0x3002u || cp == 0xFF1Fu || cp == 0xFF01u || cp == 0x061Fu || cp == 0x06D4u || cp == 0x0964u) {
            while (i < t.size()) {
                size_t peek = i;
                const uint32_t ncp = decodeUtf8Codepoint(t, peek);
                if (ncp == 0x3002u || ncp == 0xFF1Fu || ncp == 0xFF01u || isClosingQuoteOrBracketCp(ncp)) {
                    i = peek;
                } else {
                    break;
                }
            }
            pieceEnd = i;
            isSplit = true;
        }
        if (isSplit) {
            std::string piece = trimAscii(t.substr(segStart, pieceEnd - segStart));
            if (hasCaptionSpokenToken(piece)) out.push_back(std::move(piece));
            while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) ++i;
            segStart = i;
        }
    }
    if (segStart < t.size()) {
        std::string tail = trimAscii(t.substr(segStart));
        if (hasCaptionSpokenToken(tail)) out.push_back(std::move(tail));
    }
    return out;
}

bool captionTextAlreadyPureTargetLang(const std::string& text, const std::string& targetLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return true;

    const ScriptCounts sc = countScriptsUtf8(trimmed);
    if (sc.total() == 0) return true;

    const int otherScripts = sc.hebrew + sc.indic + sc.unspacedBrahmic + sc.otherAlpha;
    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const LatinWordStats lat = analyzeLatinWordsUtf8(trimmed);

    const bool isTradZhTarget = (low.find("traditional") != std::string::npos || low.find("taiwan") != std::string::npos ||
                                 low.find("hong kong") != std::string::npos || low == "zh-hant" || low == "zh-tw" || low == "zh-hk" ||
                                 targetLang.find("\xE7\xB9\x81\xE4\xBD\x93") != std::string::npos ||
                                 targetLang.find("\xE7\xB9\x81\xE9\xAB\x94") != std::string::npos);
    const bool isZhTarget = isTradZhTarget ||
                            (low.find("chinese") != std::string::npos ||
                             low.find("zh") != std::string::npos ||
                             low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZhTarget) {
        if (sc.cjk == 0) return false;
        if (sc.kana > 0 || sc.hangul > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) {
            return false;
        }
        if (lat.diacriticWords > 0) return false;
        if (lat.nonAcronymWords >= 2) return false;
        if (lat.nonAcronymWords == 1 && sc.cjk < 3) return false;
        if (sc.latin >= 12 && sc.cjk < sc.latin) return false;
        if (isTradZhTarget && hasSimplifiedOnlyHanUtf8(trimmed)) return false;
        return true;
    }
    if (low.find("japanese") != std::string::npos || low == "ja") {
        if (sc.kana == 0) return false;
        if (sc.hangul > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.cjkAll() >= sc.latin);
    }
    if (low.find("korean") != std::string::npos || low == "ko") {
        if (sc.hangul == 0) return false;
        if (sc.kana > 0 || sc.cjk > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.hangul >= sc.latin);
    }
    if (low.find("russian") != std::string::npos || low == "ru") {
        if (sc.cyrillic == 0 || hasNonRussianCyrillicUtf8(trimmed)) return false;
        if (sc.cjkAll() > 0 || sc.arabic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.cyrillic >= sc.latin);
    }
    if (low.find("arabic") != std::string::npos || low == "ar") {
        if (sc.arabic == 0 || hasNonArabicPersianUrduUtf8(trimmed)) return false;
        if (sc.cjkAll() > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.arabic >= sc.latin);
    }
    if (low.find("greek") != std::string::npos || low == "el") {
        if (sc.greek == 0) return false;
        if (sc.cjkAll() > 0 || sc.cyrillic > 0 || sc.arabic > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.greek >= sc.latin);
    }
    if (sc.latin > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && sc.arabic == 0 && sc.greek == 0 && otherScripts == 0) {
        const LatinLanguageSignals sig = analyzeLatinLanguageSignals(trimmed);
        if (sig.wordCount == 0 || hasIncompatibleLatinForeignSignal(low, lat, sig)) return false;
        if (low.find("english") != std::string::npos || low == "en" || low.rfind("en-", 0) == 0) {
            return (sig.enPoints >= 2 && sig.enPoints * 5 >= sig.wordCount) ||
                   (sig.enPoints >= 1 && sig.wordCount <= 4);
        }
        auto matchLatinScore = [&](int score) { return score >= 2 && score * 5 >= sig.wordCount; };
        if (low.find("turkish") != std::string::npos || low == "tr") {
            return matchLatinScore(sig.trPoints + (sig.hasTurkishGlyph ? 2 : 0));
        }
        if (low.find("german") != std::string::npos || low == "de") {
            return matchLatinScore(sig.dePoints + (sig.hasEszett ? 2 : 0));
        }
        if (low.find("spanish") != std::string::npos || low == "es") {
            return matchLatinScore(sig.esPoints + (sig.hasInvPunct ? 2 : 0) + (sig.hasEnye ? 2 : 0));
        }
        if (low.find("french") != std::string::npos || low == "fr") {
            return matchLatinScore(sig.frPoints + (sig.hasFrenchOe ? 2 : 0));
        }
        if (low.find("portuguese") != std::string::npos || low == "pt") {
            return matchLatinScore(sig.ptPoints + (sig.hasPortNasal ? 2 : 0));
        }
        if (low.find("italian") != std::string::npos || low == "it") {
            return matchLatinScore(sig.itPoints);
        }
    }
    return false;
}

bool captionTextCanPlausiblyBeTargetLang(const std::string& text, const std::string& targetLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return true;
    const ScriptCounts sc = countScriptsUtf8(trimmed);
    if (sc.total() == 0) return true;

    const int otherScripts = sc.hebrew + sc.indic + sc.unspacedBrahmic + sc.otherAlpha;
    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const bool isZhTarget = (low.find("chinese") != std::string::npos ||
                             low.find("zh") != std::string::npos ||
                             low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZhTarget) {
        if (sc.cjk == 0) return false;
        if (sc.kana > 0 || sc.hangul > 0 || sc.cyrillic > 0 || sc.arabic > 0 || sc.greek > 0 || otherScripts > 0) {
            return false;
        }
        return sc.cjk * 2 >= sc.latin;
    }
    if (low.find("japanese") != std::string::npos || low == "ja") {
        return (sc.kana > 0 || sc.cjk > 0) && sc.hangul == 0 && sc.cyrillic == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (low.find("korean") != std::string::npos || low == "ko") {
        return sc.hangul > 0 && sc.kana == 0 && sc.cyrillic == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (low.find("russian") != std::string::npos || low == "ru") {
        return sc.cyrillic > 0 && sc.cjkAll() == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (low.find("arabic") != std::string::npos || low == "ar") {
        return sc.arabic > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && otherScripts == 0;
    }
    if (low.find("greek") != std::string::npos || low == "el") {
        return sc.greek > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (isKnownLatinTargetLanguageName(low)) {
        return sc.latin > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && sc.arabic == 0 && sc.greek == 0 && otherScripts == 0;
    }
    return otherScripts > 0 || sc.latin > 0;
}

bool isUntranslatedCaptionEcho(const std::string& originalText,
                               const std::string& candidateTrans,
                               const std::string& targetLang) {
    const std::string orig = trimAscii(originalText);
    const std::string trans = trimAscii(candidateTrans);
    if (orig.empty() || trans.empty()) return false;
    if (captionTextAlreadyPureTargetLang(orig, targetLang)) return false;
    if (isShortBrandOrProperToken(orig) && isShortBrandOrProperToken(trans)) return false;

    const std::string nOrig = normalizeCaptionCompareKey(orig);
    const std::string nTrans = normalizeCaptionCompareKey(trans);
    if (nOrig.size() >= 2 && nOrig == nTrans) return true;

    const ScriptCounts oSc = countScriptsUtf8(orig);
    const ScriptCounts tSc = countScriptsUtf8(trans);
    if (tSc.total() == 0) return false;

    const int tOther = tSc.hebrew + tSc.indic + tSc.unspacedBrahmic + tSc.otherAlpha;
    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const bool isZh = (low.find("chinese") != std::string::npos ||
                       low.find("zh") != std::string::npos ||
                       low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZh) {
        if (tSc.cjk == 0 &&
            (tSc.hangul > 0 || tSc.kana > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tSc.greek > 0 || tOther > 0 ||
             (tSc.latin >= 3 && oSc.latin >= 3))) {
            return true;
        }
        if (tSc.hangul > 0 && tSc.hangul >= tSc.cjk) return true;
        if (tSc.kana > 0 && tSc.kana >= tSc.cjk) return true;
        if (tOther > 0 && tOther >= tSc.cjk) return true;
        return false;
    }
    if (low.find("japanese") != std::string::npos || low == "ja") {
        return (tSc.kana == 0 && tSc.cjk == 0) &&
               (tSc.hangul > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("korean") != std::string::npos || low == "ko") {
        return tSc.hangul == 0 &&
               (tSc.cjk > 0 || tSc.kana > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("russian") != std::string::npos || low == "ru") {
        return tSc.cyrillic == 0 && (tSc.cjkAll() > 0 || tSc.arabic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("arabic") != std::string::npos || low == "ar") {
        return tSc.arabic == 0 && (tSc.cjkAll() > 0 || tSc.cyrillic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (isKnownLatinTargetLanguageName(low)) {
        return tSc.latin == 0 && (tSc.cjkAll() > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tSc.greek > 0 || tOther > 0);
    }
    return false;
}

bool captionVerifiedApiSameLanguage(const std::string& inLang,
                                    const std::string& targetLanguage,
                                    const std::string& text) {
    const std::string trimmed = trimAscii(text);
    if (inLang.empty() || trimmed.empty()) return false;
    const std::string targetBcp = mapTargetLanguageToBcp47(targetLanguage);
    if (!bcp47MatchesTargetLanguage(inLang, targetBcp.empty() ? targetLanguage : targetBcp)) return false;
    if (!captionTextCanPlausiblyBeTargetLang(trimmed, targetLanguage)) return false;

    const std::string low = toLowerAscii(targetLanguage.empty() ? "Simplified Chinese" : targetLanguage);
    if (low.find("chinese") != std::string::npos || low.find("zh") != std::string::npos ||
        low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos ||
        low.find("korean") != std::string::npos || low == "ko" ||
        low.find("russian") != std::string::npos || low == "ru" ||
        low.find("arabic") != std::string::npos || low == "ar") {
        return captionTextAlreadyPureTargetLang(trimmed, targetLanguage);
    }
    const LatinWordStats lat = analyzeLatinWordsUtf8(trimmed);
    if (low.find("japanese") != std::string::npos || low == "ja") {
        const ScriptCounts sc = countScriptsUtf8(trimmed);
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && sc.cjkAll() >= sc.latin;
    }
    if (low.find("english") != std::string::npos || low == "en" || low.rfind("en-", 0) == 0) {
        if (lat.diacriticWords >= 2) return false;
        const LatinLanguageSignals sig = analyzeLatinLanguageSignals(trimmed);
        if (sig.hasInvPunct || sig.nonEnVetoHits >= 2) return false;
    }
    return true;
}

bool captionTextCanBeUnmarkedSameLanguage(const std::string& text, const std::string& targetLanguage) {
    const std::string trimmed = trimAscii(text);
    if (!captionTextCanPlausiblyBeTargetLang(trimmed, targetLanguage)) return false;
    const std::string low = toLowerAscii(targetLanguage.empty() ? "Simplified Chinese" : targetLanguage);
    if (isKnownLatinTargetLanguageName(low)) {
        return !hasIncompatibleLatinForeignSignal(low, analyzeLatinWordsUtf8(trimmed), analyzeLatinLanguageSignals(trimmed));
    }
    return true;
}

bool evaluateCaptionTurnSameLanguage(const std::string& detectedLanguageCode,
                                     const std::string& targetLanguage,
                                     const std::string& text,
                                     bool isFinal,
                                     bool& ioStreamSameLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty() || !hasCaptionSpokenToken(trimmed)) return ioStreamSameLang;

    const std::string effTarget = targetLanguage.empty() ? "Simplified Chinese" : targetLanguage;
    const std::string targetBcp = mapTargetLanguageToBcp47(effTarget);
    const std::string matchCode = targetBcp.empty() ? effTarget : targetBcp;

    // 1. Explicit ASR language mismatch breaks same-language mode immediately (0ms language-change resume).
    if (!detectedLanguageCode.empty() && !bcp47MatchesTargetLanguage(detectedLanguageCode, matchCode)) {
        ioStreamSameLang = false;
        return false;
    }
    // 2. Non-target script presence breaks same-language mode immediately (0ms foreign/code-switch resume).
    if (!captionTextCanPlausiblyBeTargetLang(trimmed, effTarget)) {
        ioStreamSameLang = false;
        return false;
    }
    // 3. Direct ASR + script verification OR intrinsic pure target-language verification.
    if (captionVerifiedApiSameLanguage(detectedLanguageCode, effTarget, trimmed) ||
        captionTextAlreadyPureTargetLang(trimmed, effTarget)) {
        ioStreamSameLang = true;
        return true;
    }

    // 4. Not directly confirmed on this frame: check whether an active same-language stream can safely
    //    bridge a short ambiguous turn onset (e.g. 1-2 noun words before ASR emits `languageCode`),
    //    or whether foreign/code-switched words demand immediate translation.
    if (!ioStreamSameLang) return false;

    const std::string low = toLowerAscii(effTarget);
    const ScriptCounts sc = countScriptsUtf8(trimmed);
    const LatinWordStats lat = analyzeLatinWordsUtf8(trimmed);
    if (low.find("japanese") != std::string::npos || low == "ja") {
        if (!isFinal && sc.cjk > 0 && sc.cjk <= 6 && lat.diacriticWords == 0 && lat.nonAcronymWords == 0) {
            return true;
        }
        ioStreamSameLang = false;
        return false;
    }
    if (isKnownLatinTargetLanguageName(low)) {
        const LatinLanguageSignals sig = analyzeLatinLanguageSignals(trimmed);
        if (!hasIncompatibleLatinForeignSignal(low, lat, sig) &&
            sig.wordCount <= 3 && (!isFinal || sig.wordCount <= 2)) {
            return true;
        }
    }
    ioStreamSameLang = false;
    return false;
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

std::vector<uint32_t> decodeNormCodepoints(const std::string& normUtf8) {
    std::vector<uint32_t> cps;
    cps.reserve(normUtf8.size());
    for (size_t i = 0; i < normUtf8.size(); ) cps.push_back(decodeUtf8Codepoint(normUtf8, i));
    return cps;
}

uint64_t packCpNgram(const std::vector<uint32_t>& cps, size_t start, size_t n) {
    uint64_t h = 0;
    for (size_t k = 0; k < n; ++k) h = (h << 21) | (cps[start + k] & 0x1FFFFFu);
    return h;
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
                                         const std::string& committedAnchor) {
    if (committedNormCps == 0) {
        size_t s = 0;
        while (s < fullText.size() && (fullText[s] == ' ' || fullText[s] == '\t' || fullText[s] == '\r' || fullText[s] == '\n')) ++s;
        return s;
    }

    size_t targetCps = committedNormCps;
    bool matchedAnchor = false;
    if (!committedAnchor.empty()) {
        const std::string fullNorm = normalizeCaptionCompareKey(fullText);
        if (!fullNorm.empty()) {
            const auto fullCpBytes = buildCpByteOffsets(fullNorm);
            size_t searchByte = 0, bestEndCps = 0, bestDist = static_cast<size_t>(-1);
            while (searchByte < fullNorm.size()) {
                const size_t found = fullNorm.find(committedAnchor, searchByte);
                if (found == std::string::npos) break;
                const size_t endCps = byteToCpIndex(fullCpBytes, found + committedAnchor.size());
                const size_t dist = (endCps >= committedNormCps) ? (endCps - committedNormCps) : (committedNormCps - endCps);
                if (dist < bestDist) { bestDist = dist; bestEndCps = endCps; }
                size_t nextB = found;
                decodeUtf8Codepoint(fullNorm, nextB);
                searchByte = nextB;
            }
            if (bestEndCps > 0) {
                targetCps = bestEndCps;
                matchedAnchor = true;
            } else {
                const auto aPos = buildCpByteOffsets(committedAnchor);
                for (size_t tc : { size_t{ 10u }, size_t{ 7u }, size_t{ 4u }, size_t{ 3u } }) {
                    if (matchedAnchor || aPos.size() <= tc) continue;
                    const std::string shortTail = committedAnchor.substr(aPos[aPos.size() - tc]);
                    size_t sb = 0, bEnd = 0, bDist = (tc >= 7u) ? 13u : ((tc >= 4u) ? 7u : 5u);
                    while (sb < fullNorm.size()) {
                        const size_t f = fullNorm.find(shortTail, sb);
                        if (f == std::string::npos) break;
                        const size_t ec = byteToCpIndex(fullCpBytes, f + shortTail.size());
                        const size_t d = (ec >= committedNormCps) ? (ec - committedNormCps) : (committedNormCps - ec);
                        if (d < bDist) { bDist = d; bEnd = ec; }
                        size_t nb = f;
                        decodeUtf8Codepoint(fullNorm, nb);
                        sb = nb;
                    }
                    if (bEnd > 0) { targetCps = bEnd; matchedAnchor = true; }
                }
            }
        }
    }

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
        }
        prevRawCp = cp;
    }
    if (seen < targetCps || i >= fullText.size()) return fullText.size();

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
                                     const std::string& committedAnchor) {
    const size_t cut = findUncommittedTurnTailByteOffset(fullText, committedNormCps, committedAnchor);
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

bool doesLineCoverPrevPrefix(const std::string& prevOrig, const std::string& candidateLine) {
    const std::string normPrev = normalizeCaptionCompareKey(prevOrig);
    const std::string normCand = normalizeCaptionCompareKey(candidateLine);
    if (normPrev.empty() || normCand.empty()) return false;
    const auto prevCps = decodeNormCodepoints(normPrev);
    const auto candCps = decodeNormCodepoints(normCand);
    const size_t gramN = (prevCps.size() >= 6u) ? 3u : ((prevCps.size() >= 2u) ? 2u : 1u);
    if (candCps.size() < gramN) return normCand == normPrev;

    const size_t winEnd = std::min(candCps.size(), prevCps.size() + 24u);
    std::unordered_set<uint64_t> candGrams;
    candGrams.reserve(winEnd);
    for (size_t i = 0; i + gramN <= winEnd; ++i) candGrams.insert(packCpNgram(candCps, i, gramN));

    const size_t total = prevCps.size() - gramN + 1u;
    size_t matched = 0;
    for (size_t i = 0; i < total; ++i) {
        if (candGrams.find(packCpNgram(prevCps, i, gramN)) != candGrams.end()) ++matched;
    }
    return matched * 10u >= total * 5u;
}

bool areCommittedLinesGroundedInSource(const std::string& sourceText,
                                       const std::vector<CaptionCommittedLine>& lines) {
    if (lines.empty()) return false;
    const std::string srcNorm = normalizeCaptionCompareKey(sourceText);
    const auto srcCps = decodeNormCodepoints(srcNorm);
    if (srcCps.empty()) return false;

    const size_t gramN = (srcCps.size() >= 6u) ? 3u : ((srcCps.size() >= 2u) ? 2u : 1u);
    std::unordered_map<uint64_t, size_t> firstPos;
    std::unordered_map<uint64_t, size_t> lastPos;
    firstPos.reserve(srcCps.size());
    lastPos.reserve(srcCps.size());
    for (size_t i = 0; i + gramN <= srcCps.size(); ++i) {
        const uint64_t g = packCpNgram(srcCps, i, gramN);
        firstPos.emplace(g, i);
        lastPos[g] = i;
    }

    size_t totalLineCps = 0;
    size_t minForwardCp = 0;
    bool checkedFirst = false;
    for (const auto& line : lines) {
        const std::string ln = normalizeCaptionCompareKey(line.orig);
        if (ln.empty()) continue;
        const auto lnCps = decodeNormCodepoints(ln);
        totalLineCps += lnCps.size();
        if (totalLineCps > srcCps.size() + 12u) return false;

        size_t firstAnchorPos = std::string::npos;
        if (lnCps.size() < gramN) {
            const size_t bytePos = srcNorm.find(ln);
            if (bytePos == std::string::npos) return false;
            firstAnchorPos = countUtf8Codepoints(srcNorm.substr(0, bytePos));
            const size_t lastBytePos = srcNorm.rfind(ln);
            const size_t lastAnchorCp = countUtf8Codepoints(srcNorm.substr(0, lastBytePos));
            if (lastAnchorCp + 4u < minForwardCp) return false;
        } else {
            const size_t total = lnCps.size() - gramN + 1u;
            size_t matched = 0, forwardMatched = 0;
            for (size_t i = 0; i < total; ++i) {
                const uint64_t g = packCpNgram(lnCps, i, gramN);
                auto it = firstPos.find(g);
                if (it != firstPos.end()) {
                    ++matched;
                    if (firstAnchorPos == std::string::npos && i < 16u) firstAnchorPos = it->second;
                    if (lastPos[g] + 4u >= minForwardCp) ++forwardMatched;
                }
            }
            if (matched * 10u < total * 5u || forwardMatched * 10u < total * 4u) return false;
        }
        if (!checkedFirst) {
            if (firstAnchorPos == std::string::npos ||
                firstAnchorPos > std::max<size_t>(32u, srcCps.size() / 4u)) {
                return false;
            }
            checkedFirst = true;
        }
        minForwardCp = std::min(srcCps.size(), minForwardCp + (lnCps.size() * 2u) / 3u);
    }
    return totalLineCps > 0 && totalLineCps <= srcCps.size() + 12u;
}

size_t countConfirmedLeadingLines(const std::string& prevUncommitted,
                                  const std::vector<CaptionCommittedLine>& lines,
                                  const std::string& currentTailAfterAll) {
    if (lines.empty()) return 0;
    const std::string prevNorm = normalizeCaptionCompareKey(prevUncommitted);
    const auto prevCps = decodeNormCodepoints(prevNorm);
    if (prevCps.empty()) return 0;

    size_t searchCp = 0;
    size_t confirmed = 0;
    for (size_t k = 0; k < lines.size(); ++k) {
        const std::string lnNorm = normalizeCaptionCompareKey(lines[k].orig);
        const auto lnCps = decodeNormCodepoints(lnNorm);
        if (lnCps.empty()) { ++confirmed; continue; }

        const size_t gramN = (lnCps.size() >= 12u) ? 3u : 2u;
        if (lnCps.size() < gramN) {
            size_t foundCp = std::string::npos;
            for (size_t p = searchCp; p < prevCps.size(); ++p) {
                if (prevCps[p] == lnCps[0]) { foundCp = p; break; }
            }
            if (foundCp == std::string::npos) break;
            searchCp = foundCp + 1u;
            ++confirmed;
            continue;
        }

        // 1. Locate opening anchor (first matching gram within opening 10 CPs -> tolerates contractions/filler edits).
        size_t headCp = std::string::npos;
        const size_t maxHeadOffset = std::min<size_t>(10u, lnCps.size() - gramN);
        for (size_t off = 0; off <= maxHeadOffset && headCp == std::string::npos; ++off) {
            const uint64_t g = packCpNgram(lnCps, off, gramN);
            for (size_t p = searchCp; p + gramN <= prevCps.size(); ++p) {
                if (packCpNgram(prevCps, p, gramN) == g) {
                    headCp = (p >= off) ? (p - off) : 0u;
                    break;
                }
            }
        }
        if (headCp == std::string::npos) break;

        // 2. Verify >= 55% body n-gram overlap inside `[headCp .. headCp + lnCps.size() + 14]`.
        const size_t winEnd = std::min(prevCps.size(), headCp + lnCps.size() + 14u);
        if (winEnd < headCp + gramN) break;
        std::unordered_map<uint64_t, size_t> winLastEnd;
        winLastEnd.reserve(winEnd - headCp);
        for (size_t p = headCp; p + gramN <= winEnd; ++p) {
            winLastEnd[packCpNgram(prevCps, p, gramN)] = p + gramN;
        }
        const size_t totalGrams = lnCps.size() - gramN + 1u;
        size_t bodyHits = 0;
        for (size_t i = 0; i < totalGrams; ++i) {
            if (winLastEnd.find(packCpNgram(lnCps, i, gramN)) != winLastEnd.end()) ++bodyHits;
        }
        if (bodyHits * 100u < totalGrams * 55u) break;

        // 3. Closing boundary check: blocks newly appended trailing words while tolerating end-of-line homophone fixes & number/contraction expansions!
        bool tailConfirmed = false;
        size_t confirmedEndCp = headCp + lnCps.size();
        const size_t endSlack = std::max<size_t>(4u, lnCps.size() / 4u);
        const size_t minExpectedEnd = headCp + ((lnCps.size() > endSlack) ? (lnCps.size() - endSlack) : lnCps.size());
        const size_t tailGramStart = (totalGrams > 3u) ? (totalGrams - 3u) : 0u;
        for (size_t i = totalGrams; i > tailGramStart; --i) {
            auto it = winLastEnd.find(packCpNgram(lnCps, i - 1u, gramN));
            if (it != winLastEnd.end() && it->second >= minExpectedEnd) {
                tailConfirmed = true;
                confirmedEndCp = it->second;
                break;
            }
        }
        if (!tailConfirmed) {
            const std::string& nextOrig = (k + 1u < lines.size()) ? lines[k + 1u].orig : currentTailAfterAll;
            const auto nextCps = decodeNormCodepoints(normalizeCaptionCompareKey(nextOrig));
            if (nextCps.size() >= 6u) {
                const uint64_t nextHeadGram = packCpNgram(nextCps, 0, 3u);
                const size_t afterStart = headCp + (lnCps.size() * 3u) / 4u;
                const size_t afterLim = std::min(prevCps.size(), headCp + lnCps.size() + 14u);
                for (size_t p = afterStart; p + 3u <= afterLim; ++p) {
                    if (packCpNgram(prevCps, p, 3u) == nextHeadGram) {
                        tailConfirmed = true;
                        confirmedEndCp = p;
                        break;
                    }
                }
            }
        }
        if (!tailConfirmed) break;

        searchCp = std::min(prevCps.size(), confirmedEndCp);
        ++confirmed;
    }
    return confirmed;
}

} // namespace hoverdict
