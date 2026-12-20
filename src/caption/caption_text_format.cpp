#include "caption/caption_text_format.h"
#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <vector>

namespace hoverdict {

namespace {

bool isAsciiAlpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool isAsciiDigit(char c) {
    return (c >= '0' && c <= '9');
}

bool isAsciiAlnum(char c) {
    return isAsciiAlpha(c) || isAsciiDigit(c);
}

bool lookupLatexSymbol(const std::string& cmd, uint32_t& outCp) {
    struct Entry { const char* name; uint32_t cp; };
    static constexpr Entry kTable[] = {
        // Greek lowercase
        { "alpha", 0x03B1u }, { "beta", 0x03B2u }, { "gamma", 0x03B3u }, { "delta", 0x03B4u },
        { "epsilon", 0x03B5u }, { "varepsilon", 0x03B5u }, { "zeta", 0x03B6u }, { "eta", 0x03B7u },
        { "theta", 0x03B8u }, { "vartheta", 0x03B8u }, { "iota", 0x03B9u }, { "kappa", 0x03BAu },
        { "lambda", 0x03BBu }, { "mu", 0x03BCu }, { "nu", 0x03BDu }, { "xi", 0x03BEu },
        { "pi", 0x03C0u }, { "varpi", 0x03C0u }, { "rho", 0x03C1u }, { "varrho", 0x03C1u },
        { "sigma", 0x03C3u }, { "varsigma", 0x03C2u }, { "tau", 0x03C4u }, { "upsilon", 0x03C5u },
        { "phi", 0x03C6u }, { "varphi", 0x03C6u }, { "chi", 0x03C7u }, { "psi", 0x03C8u },
        { "omega", 0x03C9u },
        // Greek uppercase
        { "Gamma", 0x0393u }, { "Delta", 0x0394u }, { "Theta", 0x0398u }, { "Lambda", 0x039Bu },
        { "Xi", 0x039Eu }, { "Pi", 0x03A0u }, { "Sigma", 0x03A3u }, { "Upsilon", 0x03A5u },
        { "Phi", 0x03A6u }, { "Psi", 0x03A8u }, { "Omega", 0x03A9u },
        // Operators, relations, arrows, calculus, sets
        { "times", 0x00D7u }, { "div", 0x00F7u }, { "pm", 0x00B1u }, { "mp", 0x2213u },
        { "cdot", 0x00B7u }, { "ast", 0x2217u }, { "star", 0x22C6u }, { "circ", 0x00B0u },
        { "degree", 0x00B0u }, { "prime", 0x2032u },
        { "le", 0x2264u }, { "leq", 0x2264u }, { "leqslant", 0x2264u },
        { "ge", 0x2265u }, { "geq", 0x2265u }, { "geqslant", 0x2265u },
        { "ne", 0x2260u }, { "neq", 0x2260u }, { "approx", 0x2248u }, { "equiv", 0x2261u },
        { "sim", 0x223Cu }, { "simeq", 0x2243u }, { "cong", 0x2245u }, { "propto", 0x221Du },
        { "ll", 0x226Au }, { "gg", 0x226Bu },
        { "infty", 0x221Eu }, { "partial", 0x2202u }, { "nabla", 0x2207u },
        { "sum", 0x2211u }, { "prod", 0x220Fu }, { "int", 0x222Bu }, { "oint", 0x222Eu },
        { "to", 0x2192u }, { "rightarrow", 0x2192u }, { "longrightarrow", 0x2192u },
        { "leftarrow", 0x2190u }, { "longleftarrow", 0x2190u }, { "leftrightarrow", 0x2194u },
        { "Rightarrow", 0x21D2u }, { "implies", 0x21D2u }, { "Leftarrow", 0x21D0u },
        { "Leftrightarrow", 0x21D4u }, { "iff", 0x21D4u }, { "mapsto", 0x21A6u },
        { "in", 0x2208u }, { "notin", 0x2209u }, { "subset", 0x2282u }, { "subseteq", 0x2286u },
        { "supset", 0x2283u }, { "supseteq", 0x2287u }, { "cup", 0x222Au }, { "cap", 0x2229u },
        { "forall", 0x2200u }, { "exists", 0x2203u }, { "emptyset", 0x2205u }, { "varnothing", 0x2205u },
        { "neg", 0x00ACu }, { "lnot", 0x00ACu }, { "land", 0x2227u }, { "lor", 0x2228u },
        { "angle", 0x2220u }, { "perp", 0x22A5u }, { "parallel", 0x2225u }, { "triangle", 0x25B3u },
        { "therefore", 0x2234u }, { "because", 0x2235u },
        { "ldots", 0x2026u }, { "cdots", 0x2026u }, { "dots", 0x2026u }, { "vdots", 0x22EEu }
    };
    for (const auto& e : kTable) {
        if (cmd == e.name) {
            outCp = e.cp;
            return true;
        }
    }
    return false;
}

bool isLatexFunctionWord(const std::string& cmd) {
    static constexpr const char* kFuncs[] = {
        "sin", "cos", "tan", "cot", "sec", "csc", "arcsin", "arccos", "arctan",
        "sinh", "cosh", "tanh", "log", "ln", "exp", "lim", "sup", "inf",
        "max", "min", "arg", "det", "gcd", "mod", "bmod", "pmod", "deg", "dim", "ker", "Pr"
    };
    for (const char* f : kFuncs) {
        if (cmd == f) return true;
    }
    return false;
}

bool isLatexWrapperCommand(const std::string& cmd) {
    static constexpr const char* kWrappers[] = {
        "text", "textrm", "textbf", "textit", "mathrm", "mathbf", "mathit", "mathsf",
        "mathtt", "mathcal", "mathbb", "mathfrak", "operatorname", "boldsymbol",
        "overline", "underline", "hat", "widehat", "tilde", "widetilde", "vec", "bar", "dot", "ddot",
        "boxed", "color"
    };
    for (const char* w : kWrappers) {
        if (cmd == w) return true;
    }
    return false;
}

bool isLatexIgnoredSizer(const std::string& cmd) {
    static constexpr const char* kSizers[] = {
        "left", "right", "big", "Big", "bigg", "Bigg", "bigl", "bigr", "Bigl", "Bigr",
        "displaystyle", "textstyle", "scriptstyle", "limits", "nolimits", "rm", "bf", "it"
    };
    for (const char* s : kSizers) {
        if (cmd == s) return true;
    }
    return false;
}

bool superscriptCodepoint(char c, uint32_t& outCp) {
    switch (c) {
        case '0': outCp = 0x2070u; return true;
        case '1': outCp = 0x00B9u; return true;
        case '2': outCp = 0x00B2u; return true;
        case '3': outCp = 0x00B3u; return true;
        case '4': case '5': case '6': case '7': case '8': case '9':
            outCp = 0x2070u + static_cast<uint32_t>(c - '0'); return true;
        case '+': outCp = 0x207Au; return true;
        case '-': outCp = 0x207Bu; return true;
        case '=': outCp = 0x207Cu; return true;
        case '(': outCp = 0x207Du; return true;
        case ')': outCp = 0x207Eu; return true;
        case 'i': outCp = 0x2071u; return true;
        case 'n': outCp = 0x207Fu; return true;
        case 'x': outCp = 0x02E3u; return true;
        case 'y': outCp = 0x02B8u; return true;
        case 'k': outCp = 0x1D4Fu; return true;
        case 'm': outCp = 0x1D50u; return true;
        case 't': outCp = 0x1D57u; return true;
        case 'T': outCp = 0x1D40u; return true;
        default: return false;
    }
}

bool subscriptCodepoint(char c, uint32_t& outCp) {
    if (c >= '0' && c <= '9') {
        outCp = 0x2080u + static_cast<uint32_t>(c - '0');
        return true;
    }
    switch (c) {
        case '+': outCp = 0x208Au; return true;
        case '-': outCp = 0x208Bu; return true;
        case '=': outCp = 0x208Cu; return true;
        case '(': outCp = 0x208Du; return true;
        case ')': outCp = 0x208Eu; return true;
        case 'a': outCp = 0x2090u; return true;
        case 'e': outCp = 0x2091u; return true;
        case 'o': outCp = 0x2092u; return true;
        case 'x': outCp = 0x2093u; return true;
        case 'h': outCp = 0x2095u; return true;
        case 'k': outCp = 0x2096u; return true;
        case 'l': outCp = 0x2097u; return true;
        case 'm': outCp = 0x2098u; return true;
        case 'n': outCp = 0x2099u; return true;
        case 'p': outCp = 0x209Au; return true;
        case 's': outCp = 0x209Bu; return true;
        case 't': outCp = 0x209Cu; return true;
        case 'i': outCp = 0x1D62u; return true;
        case 'r': outCp = 0x1D63u; return true;
        case 'u': outCp = 0x1D64u; return true;
        case 'v': outCp = 0x1D65u; return true;
        case 'j': outCp = 0x2C7Cu; return true;
        default: return false;
    }
}

bool extractBracedGroup(const std::string& s, size_t& pos, std::string& out) {
    while (pos < s.size() && s[pos] == ' ') ++pos;
    if (pos >= s.size()) return false;
    if (s[pos] != '{') {
        // Single-token fallback (e.g. \frac12 or ^2 or ^\circ)
        if (s[pos] == '\\') {
            size_t j = pos + 1;
            while (j < s.size() && isAsciiAlpha(s[j])) ++j;
            if (j == pos + 1 && j < s.size()) ++j;
            out = s.substr(pos, j - pos);
            pos = j;
            return true;
        }
        size_t next = pos;
        decodeUtf8Codepoint(s, next);
        out = s.substr(pos, next - pos);
        pos = next;
        return true;
    }
    int depth = 0;
    const size_t start = pos + 1;
    size_t i = pos;
    while (i < s.size()) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            i += 2;
            continue;
        }
        if (s[i] == '{') {
            ++depth;
        } else if (s[i] == '}') {
            --depth;
            if (depth == 0) {
                out = s.substr(start, i - start);
                pos = i + 1;
                return true;
            }
        }
        ++i;
    }
    // Unclosed brace (streaming partial): take remainder cleanly
    out = s.substr(start);
    pos = s.size();
    return true;
}

bool needsParensInFraction(const std::string& s) {
    if (s.size() <= 1) return false;
    for (char c : s) {
        if (c == '+' || c == '-' || c == ' ') return true;
    }
    return false;
}

std::string convertLatexMathInner(const std::string& inner, int depth = 0) {
    if (inner.empty() || depth > 6) return inner;
    std::string out;
    out.reserve(inner.size() + 16);

    size_t i = 0;
    while (i < inner.size()) {
        const char c = inner[i];
        if (c == '\\') {
            if (i + 1 >= inner.size()) break;
            const char nxt = inner[i + 1];
            // Escaped punctuation & spacing commands
            if (!isAsciiAlpha(nxt)) {
                i += 2;
                if (nxt == ',' || nxt == ';' || nxt == ':' || nxt == ' ') {
                    if (!out.empty() && out.back() != ' ') out.push_back(' ');
                } else if (nxt == '!') {
                    // Negative thin space -> omit
                } else if (nxt == '\\') {
                    if (!out.empty() && out.back() != ' ') out.push_back(' ');
                } else if (nxt == '{' || nxt == '}' || nxt == '%' || nxt == '$' ||
                           nxt == '&' || nxt == '#' || nxt == '_' || nxt == '|') {
                    out.push_back(nxt);
                }
                continue;
            }
            size_t j = i + 1;
            while (j < inner.size() && isAsciiAlpha(inner[j])) ++j;
            const std::string cmd = inner.substr(i + 1, j - (i + 1));
            i = j;

            if (cmd == "frac" || cmd == "dfrac" || cmd == "tfrac" || cmd == "cfrac") {
                std::string numRaw, denRaw;
                if (extractBracedGroup(inner, i, numRaw) && extractBracedGroup(inner, i, denRaw)) {
                    std::string num = trimAscii(convertLatexMathInner(numRaw, depth + 1));
                    std::string den = trimAscii(convertLatexMathInner(denRaw, depth + 1));
                    if (!num.empty() && !den.empty()) {
                        if (needsParensInFraction(num)) num = "(" + num + ")";
                        if (needsParensInFraction(den)) den = "(" + den + ")";
                        out += num + "/" + den;
                    } else if (!num.empty()) {
                        out += num;
                    }
                }
                continue;
            }
            if (cmd == "sqrt") {
                std::string rootIdx;
                while (i < inner.size() && inner[i] == ' ') ++i;
                if (i < inner.size() && inner[i] == '[') {
                    const size_t closeB = inner.find(']', i + 1);
                    if (closeB != std::string::npos) {
                        rootIdx = trimAscii(convertLatexMathInner(inner.substr(i + 1, closeB - i - 1), depth + 1));
                        i = closeB + 1;
                    }
                }
                std::string bodyRaw;
                if (extractBracedGroup(inner, i, bodyRaw)) {
                    std::string body = trimAscii(convertLatexMathInner(bodyRaw, depth + 1));
                    if (!body.empty()) {
                        if (rootIdx == "3") {
                            encodeUtf8Codepoint(0x221Bu, out); // ∛
                        } else {
                            if (!rootIdx.empty() && rootIdx != "2") {
                                bool allSup = true;
                                std::string sup;
                                for (char rc : rootIdx) {
                                    uint32_t scp = 0;
                                    if (superscriptCodepoint(rc, scp)) encodeUtf8Codepoint(scp, sup);
                                    else { allSup = false; break; }
                                }
                                out += allSup ? sup : (rootIdx + "th ");
                            }
                            encodeUtf8Codepoint(0x221Au, out); // √
                        }
                        if (needsParensInFraction(body)) out += "(" + body + ")";
                        else out += body;
                    }
                }
                continue;
            }
            if (cmd == "quad" || cmd == "qquad") {
                if (!out.empty() && out.back() != ' ') out.push_back(' ');
                continue;
            }
            if (isLatexIgnoredSizer(cmd)) {
                continue;
            }
            if (isLatexWrapperCommand(cmd)) {
                if (cmd == "color") {
                    std::string discardColor;
                    extractBracedGroup(inner, i, discardColor);
                    continue;
                }
                std::string wrapped;
                if (extractBracedGroup(inner, i, wrapped)) {
                    out += convertLatexMathInner(wrapped, depth + 1);
                }
                continue;
            }
            uint32_t symCp = 0;
            if (lookupLatexSymbol(cmd, symCp)) {
                encodeUtf8Codepoint(symCp, out);
                continue;
            }
            if (isLatexFunctionWord(cmd)) {
                out += cmd;
                continue;
            }
            // Unknown command: keep readable name without backslash
            out += cmd;
            continue;
        }

        if (c == '^' || c == '_') {
            const bool isSup = (c == '^');
            ++i;
            std::string argRaw;
            if (!extractBracedGroup(inner, i, argRaw)) continue;
            const std::string arg = trimAscii(convertLatexMathInner(argRaw, depth + 1));
            if (arg.empty()) continue;

            // Special degree / prime superscripts already converted to ° / ′
            if (isSup && (arg == "\xC2\xB0" || arg == "\xE2\x80\xB2")) {
                out += arg;
                continue;
            }

            bool allMapped = true;
            std::string mapped;
            for (char ac : arg) {
                if (ac == ' ') continue;
                uint32_t mcp = 0;
                const bool ok = isSup ? superscriptCodepoint(ac, mcp) : subscriptCodepoint(ac, mcp);
                if (!ok) { allMapped = false; break; }
                encodeUtf8Codepoint(mcp, mapped);
            }
            if (allMapped && !mapped.empty()) {
                out += mapped;
            } else {
                out.push_back(isSup ? '^' : '_');
                if (countUtf8Codepoints(arg) > 1 && isSup) out += "(" + arg + ")";
                else out += arg;
            }
            continue;
        }

        if (c == '{' || c == '}') {
            ++i;
            continue;
        }

        out.push_back(c);
        ++i;
    }

    // Collapse redundant spaces inside converted math
    std::string compact;
    compact.reserve(out.size());
    bool prevSp = false;
    for (char ch : out) {
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
            if (!compact.empty() && !prevSp) {
                compact.push_back(' ');
                prevSp = true;
            }
        } else {
            compact.push_back(ch);
            prevSp = false;
        }
    }
    return trimAscii(compact);
}

bool looksLikeInlineLatexMath(const std::string& inner) {
    if (inner.empty() || inner.size() > 180) return false;
    if (inner.front() == ' ' || inner.back() == ' ') return false;

    // Protect normal currency spans like "$5 to $10", "$100,000 and $200"
    if (isAsciiDigit(inner[0])) {
        size_t p = 0;
        while (p < inner.size() && (isAsciiDigit(inner[p]) || inner[p] == '.' || inner[p] == ',')) ++p;
        if (p < inner.size() && inner[p] == ' ') {
            size_t q = p + 1;
            size_t wordLen = 0;
            while (q < inner.size() && isAsciiAlpha(inner[q])) { ++q; ++wordLen; }
            if (wordLen >= 2) return false;
        }
    }

    bool hasLatexSyntax = false;
    bool hasMathOp = false;
    bool hasAlpha = false;
    int consecutiveWords = 0;
    int curWordLen = 0;
    for (size_t i = 0; i < inner.size(); ++i) {
        const char c = inner[i];
        if (c == '\\' || c == '^' || c == '_' || c == '{' || c == '}') {
            hasLatexSyntax = true;
        } else if (c == '=' || c == '+' || c == '-' || c == '*' || c == '/' ||
                   c == '<' || c == '>' || c == '|') {
            hasMathOp = true;
        }
        if (isAsciiAlpha(c)) {
            hasAlpha = true;
            ++curWordLen;
        } else {
            if (curWordLen >= 3) ++consecutiveWords;
            else if (c != ' ') consecutiveWords = 0;
            curWordLen = 0;
        }
        if (!hasLatexSyntax && consecutiveWords >= 2) return false;
    }
    if (curWordLen >= 3) ++consecutiveWords;

    if (hasLatexSyntax) return true;
    if (hasMathOp && consecutiveWords <= 1) {
        const char last = inner.back();
        const bool danglingBinaryOp = (last == '+' || last == '-' || last == '*' || last == '/');
        if (isAsciiDigit(inner[0]) && !hasAlpha && danglingBinaryOp) return false;
        return true;
    }
    // Short single-variable or function call math: $x$, $r$, $f(x)$, $2x$, $n$
    if (inner.size() <= 8 && consecutiveWords == 0 && hasAlpha) {
        return true;
    }
    return false;
}

std::string replaceLatexDelimitersAndBareCommands(const std::string& input, bool streamingPartial) {
    std::string out;
    out.reserve(input.size());

    size_t i = 0;
    while (i < input.size()) {
        // 1) Display math $$...$$
        if (input[i] == '$' && i + 1 < input.size() && input[i + 1] == '$') {
            const size_t close = input.find("$$", i + 2);
            if (close != std::string::npos) {
                out += convertLatexMathInner(input.substr(i + 2, close - (i + 2)));
                i = close + 2;
                continue;
            }
            if (streamingPartial) {
                const std::string tail = input.substr(i + 2);
                if (!tail.empty()) {
                    // Trim incomplete trailing \cmd while streaming
                    const size_t lastBs = tail.rfind('\\');
                    if (lastBs != std::string::npos && lastBs + 1 < tail.size()) {
                        bool onlyLetters = true;
                        for (size_t k = lastBs + 1; k < tail.size(); ++k) {
                            if (!isAsciiAlpha(tail[k])) { onlyLetters = false; break; }
                        }
                        if (onlyLetters) {
                            out += convertLatexMathInner(tail.substr(0, lastBs));
                            break;
                        }
                    }
                    out += convertLatexMathInner(tail);
                }
                break;
            }
        }

        // 2) Inline \(...\) or display \[...\]
        if (input[i] == '\\' && i + 1 < input.size() && (input[i + 1] == '(' || input[i + 1] == '[')) {
            const char closeChar = (input[i + 1] == '(') ? ')' : ']';
            const std::string closeTok = std::string("\\") + closeChar;
            const size_t close = input.find(closeTok, i + 2);
            if (close != std::string::npos) {
                out += convertLatexMathInner(input.substr(i + 2, close - (i + 2)));
                i = close + 2;
                continue;
            }
            if (streamingPartial) {
                const std::string tail = input.substr(i + 2);
                if (!tail.empty()) out += convertLatexMathInner(tail);
                break;
            }
        }

        // 3) Inline $...$
        if (input[i] == '$' && (i == 0 || input[i - 1] != '\\')) {
            const size_t close = input.find('$', i + 1);
            if (close != std::string::npos && close > i + 1) {
                const bool secondCurrency =
                    isAsciiDigit(input[i + 1]) &&
                    (close + 1 < input.size() && isAsciiDigit(input[close + 1]));
                const std::string inner = input.substr(i + 1, close - (i + 1));
                if (!secondCurrency && looksLikeInlineLatexMath(inner)) {
                    out += convertLatexMathInner(inner);
                    i = close + 1;
                    continue;
                }
            } else if (streamingPartial) {
                // Dangling `$` or `$\pi...` at the very end of an in-progress SSE stream
                const std::string tail = input.substr(i + 1);
                if (tail.empty()) {
                    // Hold bare trailing `$` so it doesn't flash right before `\pi` arrives
                    break;
                }
                if (tail[0] == '\\' || tail.find('\\') != std::string::npos ||
                    tail.find('^') != std::string::npos || tail.find('_') != std::string::npos) {
                    // Check if tail ends with an incomplete \cmd (no space/delimiter after letters)
                    const size_t lastBs = tail.rfind('\\');
                    bool trailingIncompleteCmd = (lastBs != std::string::npos);
                    if (trailingIncompleteCmd) {
                        for (size_t k = lastBs + 1; k < tail.size(); ++k) {
                            if (!isAsciiAlpha(tail[k])) { trailingIncompleteCmd = false; break; }
                        }
                    }
                    if (trailingIncompleteCmd) {
                        const std::string cmdSoFar = tail.substr(lastBs + 1);
                        uint32_t dummy = 0;
                        if (cmdSoFar.empty() || !lookupLatexSymbol(cmdSoFar, dummy)) {
                            out += convertLatexMathInner(tail.substr(0, lastBs));
                            break;
                        }
                    }
                    out += convertLatexMathInner(tail);
                    break;
                }
            }
        }

        // 4) Bare LaTeX math commands outside `$...$` (e.g. "\pi r^2" or "\approx 0.907")
        //    Guard against Windows paths like "C:\Users\pi" by requiring non-alnum / non-colon before `\`.
        if (input[i] == '\\' && i + 1 < input.size() && isAsciiAlpha(input[i + 1])) {
            const bool pathLikeBefore = (i > 0 && (isAsciiAlnum(input[i - 1]) || input[i - 1] == ':' || input[i - 1] == '\\'));
            if (!pathLikeBefore) {
                size_t j = i + 1;
                while (j < input.size() && isAsciiAlpha(input[j])) ++j;
                const std::string cmd = input.substr(i + 1, j - (i + 1));
                uint32_t symCp = 0;
                if (lookupLatexSymbol(cmd, symCp)) {
                    encodeUtf8Codepoint(symCp, out);
                    i = j;
                    continue;
                }
                if ((cmd == "frac" || cmd == "dfrac" || cmd == "sqrt") && j < input.size() &&
                    (input[j] == '{' || input[j] == '[')) {
                    size_t k = j;
                    std::string tmp1, tmp2;
                    if (cmd == "sqrt") {
                        if (k < input.size() && input[k] == '[') {
                            size_t cb = input.find(']', k + 1);
                            if (cb != std::string::npos) k = cb + 1;
                        }
                        if (extractBracedGroup(input, k, tmp1)) {
                            out += convertLatexMathInner(input.substr(i, k - i));
                            i = k;
                            continue;
                        }
                    } else if (extractBracedGroup(input, k, tmp1) && extractBracedGroup(input, k, tmp2)) {
                        out += convertLatexMathInner(input.substr(i, k - i));
                        i = k;
                        continue;
                    }
                }
            }
        }

        out.push_back(input[i]);
        ++i;
    }
    return out;
}

std::string stripMarkdownFormatting(const std::string& input, bool streamingPartial) {
    std::string s = input;

    // 1) Strip fenced code markers (```lang or ```)
    for (size_t pos = 0; (pos = s.find("```", pos)) != std::string::npos; ) {
        size_t end = pos + 3;
        while (end < s.size() && isAsciiAlpha(s[end])) ++end;
        s.erase(pos, end - pos);
    }

    // 2) Strip markdown links [label](https://...) -> label
    {
        std::string linked;
        linked.reserve(s.size());
        size_t i = 0;
        while (i < s.size()) {
            if (s[i] == '[') {
                const size_t closeBr = s.find("](", i + 1);
                if (closeBr != std::string::npos && closeBr > i + 1) {
                    const size_t closePar = s.find(')', closeBr + 2);
                    if (closePar != std::string::npos) {
                        const std::string url = s.substr(closeBr + 2, closePar - (closeBr + 2));
                        if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0 || url.rfind("www.", 0) == 0) {
                            linked.append(s, i + 1, closeBr - (i + 1));
                            i = closePar + 1;
                            continue;
                        }
                    }
                }
            }
            linked.push_back(s[i]);
            ++i;
        }
        s.swap(linked);
    }

    // 3) Strip inline code `code` -> code
    {
        std::string out;
        out.reserve(s.size());
        size_t i = 0;
        while (i < s.size()) {
            if (s[i] == '`') {
                const size_t close = s.find('`', i + 1);
                if (close != std::string::npos) {
                    out.append(s, i + 1, close - (i + 1));
                    i = close + 1;
                    continue;
                }
                if (streamingPartial) {
                    ++i;
                    continue;
                }
            }
            out.push_back(s[i]);
            ++i;
        }
        s.swap(out);
    }

    // 4) Strip **bold**, ~~strike~~, and word-boundary __bold__
    auto stripDoubleDelim = [&](const char* tok, bool requireBoundary) {
        std::string out;
        out.reserve(s.size());
        size_t i = 0;
        while (i < s.size()) {
            if (i + 1 < s.size() && s[i] == tok[0] && s[i + 1] == tok[1]) {
                const bool leftOk = !requireBoundary || i == 0 || !isAsciiAlnum(s[i - 1]);
                const size_t close = leftOk ? s.find(tok, i + 2) : std::string::npos;
                if (close != std::string::npos && close > i + 2) {
                    const bool rightOk = !requireBoundary || (close + 2 >= s.size()) || !isAsciiAlnum(s[close + 2]);
                    if (rightOk) {
                        out.append(s, i + 2, close - (i + 2));
                        i = close + 2;
                        continue;
                    }
                } else if (streamingPartial && leftOk && tok[0] != '_') {
                    // Suppress dangling unclosed ** or ~~ while streaming
                    i += 2;
                    continue;
                }
            }
            out.push_back(s[i]);
            ++i;
        }
        s.swap(out);
    };
    stripDoubleDelim("**", false);
    stripDoubleDelim("~~", false);
    stripDoubleDelim("__", true);

    // 5) Strip *italic* without touching arithmetic like "2 * 3"
    {
        std::string out;
        out.reserve(s.size());
        size_t i = 0;
        while (i < s.size()) {
            if (s[i] == '*' && i + 1 < s.size() && s[i + 1] != ' ' && s[i + 1] != '*' &&
                (i == 0 || !isAsciiAlnum(s[i - 1]))) {
                const size_t close = s.find('*', i + 1);
                if (close != std::string::npos && close > i + 1 && s[close - 1] != ' ' &&
                    (close + 1 >= s.size() || !isAsciiAlnum(s[close + 1]))) {
                    out.append(s, i + 1, close - (i + 1));
                    i = close + 1;
                    continue;
                }
            }
            out.push_back(s[i]);
            ++i;
        }
        s.swap(out);
    }

    // 6) Strip leading Markdown heading ("# ", "## ") or blockquote ("> ") prefix
    s = trimAscii(s);
    if (!s.empty() && s[0] == '#') {
        size_t h = 0;
        while (h < s.size() && h < 6 && s[h] == '#') ++h;
        if (h < s.size() && s[h] == ' ') {
            s = trimAscii(s.substr(h + 1));
        }
    }
    if (s.size() >= 2 && s[0] == '>' && s[1] == ' ') {
        s = trimAscii(s.substr(2));
    }

    // Collapse double spaces
    std::string finalOut;
    finalOut.reserve(s.size());
    bool prevSp = false;
    for (char c : s) {
        if (c == ' ') {
            if (!finalOut.empty() && !prevSp) {
                finalOut.push_back(' ');
                prevSp = true;
            }
        } else {
            finalOut.push_back(c);
            prevSp = false;
        }
    }
    return trimAscii(finalOut);
}

bool isAlreadyCleanPlainSubtitle(const std::string& raw) {
    if (raw.empty()) return true;
    const unsigned char first = static_cast<unsigned char>(raw.front());
    const unsigned char last  = static_cast<unsigned char>(raw.back());
    if (first <= 0x20u || last <= 0x20u || first == '#' || first == '>') return false;

    bool prevSpace = false;
    bool prevUnderscore = false;
    for (unsigned char c : raw) {
        if (c < 0x20u) return false;
        if (c == '$' || c == '\\' || c == '*' || c == '`' || c == '~' || c == '[') return false;
        if (c == ' ') {
            if (prevSpace) return false;
            prevSpace = true;
            prevUnderscore = false;
        } else if (c == '_') {
            if (prevUnderscore) return false;
            prevUnderscore = true;
            prevSpace = false;
        } else {
            prevSpace = false;
            prevUnderscore = false;
        }
    }
    return true;
}

} // namespace

std::string normalizeCaptionRichText(const std::string& raw, bool streamingPartial) {
    if (raw.empty()) return {};
    if (isAlreadyCleanPlainSubtitle(raw)) return raw;
    std::string s = replaceLatexDelimitersAndBareCommands(raw, streamingPartial);
    s = stripMarkdownFormatting(s, streamingPartial);
    return s;
}

namespace {

struct AsrTrapPair {
    std::string misheard;
    std::string misheardLow;
    std::string canonical;
    bool asciiLatin = false;
    bool startsWithHangul = false;
};

bool isAsciiWordChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

uint32_t decodePrevUtf8Codepoint(const std::string& s, size_t pos) {
    if (pos == 0 || pos > s.size()) return 0;
    size_t start = pos - 1;
    while (start > 0 && (static_cast<unsigned char>(s[start]) & 0xC0u) == 0x80u) {
        --start;
    }
    size_t cur = start;
    return decodeUtf8Codepoint(s, cur);
}

std::vector<AsrTrapPair> parseGlossaryAsrTraps(const std::string& glossary) {
    std::vector<AsrTrapPair> pairs;
    for (size_t pos = 0; pos < glossary.size(); ) {
        size_t sep = glossary.find(';', pos);
        if (sep == std::string::npos) sep = glossary.size();
        const std::string item = trimAscii(glossary.substr(pos, sep - pos));
        pos = sep + 1;
        if (item.empty()) continue;

        const size_t eq = item.find('=');
        const std::string lhs = (eq == std::string::npos) ? item : trimAscii(item.substr(0, eq));
        const std::string rhs = (eq == std::string::npos || eq + 1 >= item.size()) ? std::string{} : trimAscii(item.substr(eq + 1));
        if (lhs.empty()) continue;

        size_t openPos = lhs.find('(');
        size_t openLen = 1;
        const size_t fwOpen = lhs.find("\xEF\xBC\x88"); // （
        if (fwOpen != std::string::npos && (openPos == std::string::npos || fwOpen < openPos)) {
            openPos = fwOpen;
            openLen = 3;
        }
        if (openPos == std::string::npos) continue;

        size_t closePos = lhs.find(')', openPos + openLen);
        const size_t fwClose = lhs.find("\xEF\xBC\x89", openPos + openLen); // ）
        if (fwClose != std::string::npos && (closePos == std::string::npos || fwClose < closePos)) {
            closePos = fwClose;
        }
        if (closePos == std::string::npos || closePos <= openPos + openLen) continue;

        const std::string canonical = trimAscii(lhs.substr(0, openPos));
        std::string inside = trimAscii(lhs.substr(openPos + openLen, closePos - (openPos + openLen)));
        if (canonical.empty() || inside.size() < 5) continue;

        size_t prefixLen = 0;
        if (asciiStartsWithIgnoreCase(inside, "asr:")) {
            prefixLen = 4;
        } else if (inside.size() >= 6 && asciiStartsWithIgnoreCase(inside, "asr") &&
                   inside.compare(3, 3, "\xEF\xBC\x9A") == 0) {
            prefixLen = 6;
        } else {
            continue;
        }
        std::string variantsRaw = trimAscii(inside.substr(prefixLen));
        if (variantsRaw.empty()) continue;

        // Normalize variant delimiters (/, |, comma, CJK commas) to '/'
        std::string normVars;
        normVars.reserve(variantsRaw.size());
        for (size_t i = 0; i < variantsRaw.size(); ) {
            if (variantsRaw[i] == ',' || variantsRaw[i] == '|') {
                normVars.push_back('/');
                ++i;
            } else if (i + 3 <= variantsRaw.size() &&
                       (variantsRaw.compare(i, 3, "\xEF\xBC\x8C") == 0 ||
                        variantsRaw.compare(i, 3, "\xE3\x80\x81") == 0)) {
                normVars.push_back('/');
                i += 3;
            } else {
                normVars.push_back(variantsRaw[i++]);
            }
        }

        for (size_t vp = 0; vp < normVars.size(); ) {
            size_t vs = normVars.find('/', vp);
            if (vs == std::string::npos) vs = normVars.size();
            const std::string mis = trimAscii(normVars.substr(vp, vs - vp));
            vp = vs + 1;
            if (mis.empty()) continue;

            bool allAscii = true;
            bool hasAsciiLetter = false;
            for (unsigned char c : mis) {
                if (c >= 0x80u) { allAscii = false; break; }
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) hasAsciiLetter = true;
            }

            if (allAscii) {
                if (!hasAsciiLetter || mis.size() < 3) continue;
                const std::string misLow = toLowerAscii(mis);
                if (misLow == toLowerAscii(canonical)) continue;
                if (!rhs.empty() && misLow == toLowerAscii(rhs)) continue;
                pairs.push_back(AsrTrapPair{ mis, misLow, canonical, true, false });
            } else {
                if (countUtf8Codepoints(mis) < 2) continue;
                const std::string misLowU = toLowerUtf8(mis);
                if (misLowU == toLowerUtf8(canonical)) continue;
                if (!rhs.empty()) {
                    if (misLowU == toLowerUtf8(rhs)) continue;
                    const ScriptCounts rSc = countScriptsUtf8(rhs);
                    const ScriptCounts cSc = countScriptsUtf8(canonical);
                    const ScriptCounts mSc = countScriptsUtf8(mis);
                    if ((rSc.cjk > 0 && cSc.cjk == 0 && mSc.cjk > 0) ||
                        (rSc.kana > 0 && cSc.kana == 0 && mSc.kana > 0) ||
                        (rSc.hangul > 0 && cSc.hangul == 0 && mSc.hangul > 0) ||
                        (rSc.cyrillic > 0 && cSc.cyrillic == 0 && mSc.cyrillic > 0) ||
                        (rSc.arabic > 0 && cSc.arabic == 0 && mSc.arabic > 0)) {
                        continue;
                    }
                }
                size_t p0 = 0;
                const uint32_t firstCp = decodeUtf8Codepoint(mis, p0);
                pairs.push_back(AsrTrapPair{ mis, {}, canonical, false, isHangulCp(firstCp) });
            }
        }
    }

    std::sort(pairs.begin(), pairs.end(), [](const AsrTrapPair& a, const AsrTrapPair& b) {
        return a.misheard.size() > b.misheard.size();
    });
    return pairs;
}

} // namespace

std::string applyGlossaryAsrTrapRepairs(const std::string& text, const std::string& glossary) {
    if (text.empty() || glossary.size() < 7) return text;
    const std::string gLow = toLowerAscii(glossary);
    if (gLow.find("asr:") == std::string::npos && gLow.find("asr\xEF\xBC\x9A") == std::string::npos) {
        return text;
    }

    const auto pairs = parseGlossaryAsrTraps(glossary);
    if (pairs.empty()) return text;

    std::string out = text;
    for (const auto& p : pairs) {
        if (p.asciiLatin) {
            std::string low = toLowerAscii(out);
            std::string rebuilt;
            size_t cursor = 0;
            bool replacedAny = false;
            while (cursor < out.size()) {
                const size_t hit = low.find(p.misheardLow, cursor);
                if (hit == std::string::npos) break;
                const size_t end = hit + p.misheardLow.size();
                const bool leftOk = (hit == 0) || !isAsciiWordChar(out[hit - 1]);
                const bool rightOk = (end >= out.size()) || !isAsciiWordChar(out[end]);
                if (leftOk && rightOk) {
                    if (!replacedAny) {
                        rebuilt.reserve(out.size() + 16);
                        replacedAny = true;
                    }
                    rebuilt.append(out, cursor, hit - cursor);
                    std::string rep = p.canonical;
                    if (!rep.empty() && rep[0] >= 'a' && rep[0] <= 'z' &&
                        out[hit] >= 'A' && out[hit] <= 'Z') {
                        rep[0] = static_cast<char>(rep[0] - 'a' + 'A');
                    }
                    rebuilt += rep;
                    cursor = end;
                } else {
                    if (replacedAny) rebuilt.append(out, cursor, hit + 1 - cursor);
                    cursor = hit + 1;
                }
            }
            if (replacedAny) {
                rebuilt.append(out, cursor, out.size() - cursor);
                out = std::move(rebuilt);
            }
        } else {
            std::string rebuilt;
            size_t cursor = 0;
            bool replacedAny = false;
            while (cursor < out.size()) {
                const size_t hit = out.find(p.misheard, cursor);
                if (hit == std::string::npos) break;
                const size_t end = hit + p.misheard.size();
                bool boundaryOk = true;
                if (p.startsWithHangul && hit > 0) {
                    const uint32_t prevCp = decodePrevUtf8Codepoint(out, hit);
                    if (isHangulCp(prevCp)) boundaryOk = false;
                }
                if (boundaryOk) {
                    if (!replacedAny) {
                        rebuilt.reserve(out.size() + 16);
                        replacedAny = true;
                    }
                    rebuilt.append(out, cursor, hit - cursor);
                    rebuilt += p.canonical;
                    cursor = end;
                } else {
                    if (replacedAny) rebuilt.append(out, cursor, hit + 1 - cursor);
                    cursor = hit + 1;
                }
            }
            if (replacedAny) {
                rebuilt.append(out, cursor, out.size() - cursor);
                out = std::move(rebuilt);
            }
        }
    }
    return out;
}

} // namespace hoverdict
