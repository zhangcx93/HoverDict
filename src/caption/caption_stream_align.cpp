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

struct LatinWordStats { int totalWords = 0, nonAcronymWords = 0, lowercaseWords = 0, diacriticWords = 0; };

LatinWordStats analyzeLatinWordsUtf8(const std::string& text) {
    LatinWordStats st;
    size_t i = 0;
    int letterLen = 0, digitLen = 0, upperCount = 0;
    bool allUpper = true, hasDiacritic = false, hasTechConnector = false;
    auto flush = [&]() {
        if (letterLen >= 2) {
            ++st.totalWords;
            if (hasDiacritic) ++st.diacriticWords;
            const int totalLen = letterLen + digitLen;
            const bool isTechAcronym = !hasDiacritic && (
                hasTechConnector ||
                (allUpper && totalLen <= 5) ||
                (upperCount >= 2 && totalLen <= 5) ||
                (digitLen >= 1 && upperCount >= 1 && totalLen <= 6));
            if (!isTechAcronym) {
                ++st.nonAcronymWords;
                if (upperCount == 0) ++st.lowercaseWords;
            }
        }
        letterLen = digitLen = upperCount = 0;
        allUpper = true;
        hasDiacritic = hasTechConnector = false;
    };
    while (i < text.size()) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if (cp >= 'A' && cp <= 'Z') { ++letterLen; ++upperCount; }
        else if (cp >= 'a' && cp <= 'z') { ++letterLen; allUpper = false; }
        else if (cp >= '0' && cp <= '9') { ++digitLen; }
        else if (cp >= 0x00C0u && cp <= 0x024Fu && isUnicodeLetterCp(cp)) { ++letterLen; hasDiacritic = true; allUpper = false; }
        else if ((cp == '.' || cp == '_') && (letterLen + digitLen) > 0 && i < text.size() &&
                 ((text[i] >= 'A' && text[i] <= 'Z') || (text[i] >= 'a' && text[i] <= 'z') ||
                  (text[i] >= '0' && text[i] <= '9'))) {
            hasTechConnector = true;
        } else { flush(); }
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

bool hasOnlyEmbeddedLatinTermsUtf8(const std::string& trimmed,
                                   const LatinWordStats& lat,
                                   int latinCount,
                                   int nativeCount,
                                   bool cjkStyle) {
    if (lat.diacriticWords > 0) return false;
    if (lat.nonAcronymWords == 0) {
        return !(latinCount >= 12 && nativeCount < latinCount);
    }
    const LatinLanguageSignals sig = analyzeLatinLanguageSignals(trimmed);
    if (sig.enPoints > 0 || sig.nonEnVetoHits > 0) return false;
    if (lat.lowercaseWords >= 2) return false;
    if (lat.lowercaseWords == 1 && nativeCount < (cjkStyle ? 4 : 6)) return false;
    if (nativeCount < (cjkStyle ? 3 : 4)) return false;
    if (latinCount >= 12) {
        if (lat.lowercaseWords > 0 ? (nativeCount < latinCount) : (nativeCount * 2 < latinCount)) return false;
    }
    return true;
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
    // Allows embedded Title-Case brand/product proper nouns & tech acronyms (e.g. "Windows XP",
    // "Windows Vista", "Microsoft IME", "IPv4") inside a non-Latin sentence while rejecting any
    // actual English/European prose code-switching (function words, 2+ lowercase words, Latin dominance).
    auto hasOnlyEmbeddedLatinTerms = [&](int nativeCount, bool cjkStyle) -> bool {
        return hasOnlyEmbeddedLatinTermsUtf8(trimmed, lat, sc.latin, nativeCount, cjkStyle);
    };

    if (isZhTarget) {
        if (sc.cjk == 0) return false;
        if (sc.kana > 0 || sc.hangul > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) {
            return false;
        }
        if (!hasOnlyEmbeddedLatinTerms(sc.cjk, /*cjkStyle=*/true)) return false;
        if (isTradZhTarget && hasSimplifiedOnlyHanUtf8(trimmed)) return false;
        return true;
    }
    if (low.find("japanese") != std::string::npos || low == "ja") {
        if (sc.kana == 0) return false;
        if (sc.hangul > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return hasOnlyEmbeddedLatinTerms(sc.cjkAll(), /*cjkStyle=*/true);
    }
    if (low.find("korean") != std::string::npos || low == "ko") {
        if (sc.hangul == 0) return false;
        if (sc.kana > 0 || sc.cjk > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return hasOnlyEmbeddedLatinTerms(sc.hangul, /*cjkStyle=*/true);
    }
    if (low.find("russian") != std::string::npos || low == "ru") {
        if (sc.cyrillic == 0 || hasNonRussianCyrillicUtf8(trimmed)) return false;
        if (sc.cjkAll() > 0 || sc.arabic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return hasOnlyEmbeddedLatinTerms(sc.cyrillic, /*cjkStyle=*/false);
    }
    if (low.find("arabic") != std::string::npos || low == "ar") {
        if (sc.arabic == 0 || hasNonArabicPersianUrduUtf8(trimmed)) return false;
        if (sc.cjkAll() > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return hasOnlyEmbeddedLatinTerms(sc.arabic, /*cjkStyle=*/false);
    }
    if (low.find("greek") != std::string::npos || low == "el") {
        if (sc.greek == 0) return false;
        if (sc.cjkAll() > 0 || sc.cyrillic > 0 || sc.arabic > 0 || otherScripts > 0) return false;
        return hasOnlyEmbeddedLatinTerms(sc.greek, /*cjkStyle=*/false);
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
        if (sc.cjk * 2 >= sc.latin) return true;
        const LatinWordStats lat = analyzeLatinWordsUtf8(trimmed);
        return lat.diacriticWords == 0 && lat.nonAcronymWords == 0;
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
        return hasOnlyEmbeddedLatinTermsUtf8(trimmed, lat, sc.latin, sc.cjkAll(), /*cjkStyle=*/true);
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
    // 2. Non-target script presence breaks same-language mode immediately (0ms foreign/code-switch resume),
    //    except a short non-final pure acronym/model-code interim (e.g. "5950X", "CCD", "XP") inside an
    //    already-confirmed same-language stream (never regular words like "Hello", "Yes", "No", "The").
    if (!captionTextCanPlausiblyBeTargetLang(trimmed, effTarget)) {
        if (ioStreamSameLang && !isFinal) {
            const ScriptCounts sc = countScriptsUtf8(trimmed);
            const LatinWordStats lat = analyzeLatinWordsUtf8(trimmed);
            if (sc.latin > 0 && sc.latin <= 6 && sc.total() == sc.latin &&
                lat.diacriticWords == 0 && lat.nonAcronymWords == 0) {
                return true;
            }
        }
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

    const size_t maxAllowedCps = srcCps.size() + std::max<size_t>(12u, srcCps.size() / 10u);
    size_t totalLineCps = 0;
    size_t minForwardCp = 0;
    bool checkedFirst = false;
    for (const auto& line : lines) {
        const std::string ln = normalizeCaptionCompareKey(line.orig);
        if (ln.empty()) continue;
        const auto lnCps = decodeNormCodepoints(ln);
        totalLineCps += lnCps.size();
        if (totalLineCps > maxAllowedCps) return false;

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
    return totalLineCps > 0 && totalLineCps <= maxAllowedCps;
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
