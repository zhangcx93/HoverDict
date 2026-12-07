#include "dict/lemmatizer.h"
#include "common/utf8.h"

#include <unordered_map>
#include <unordered_set>

namespace hoverdict {

namespace {

bool isVowel(char c) {
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u';
}

const std::unordered_map<std::string, std::string>& irregularTable() {
    static const std::unordered_map<std::string, std::string> kMap = {
        // Common irregular verbs
        {"am", "be"}, {"is", "be"}, {"are", "be"}, {"was", "be"}, {"were", "be"}, {"been", "be"}, {"being", "be"},
        {"has", "have"}, {"had", "have"}, {"having", "have"},
        {"does", "do"}, {"did", "do"}, {"done", "do"},
        {"went", "go"}, {"gone", "go"}, {"goes", "go"},
        {"saw", "see"}, {"seen", "see"},
        {"came", "come"}, {"began", "begin"}, {"begun", "begin"},
        {"broke", "break"}, {"broken", "break"},
        {"brought", "bring"}, {"built", "build"}, {"bought", "buy"},
        {"caught", "catch"}, {"chose", "choose"}, {"chosen", "choose"},
        {"dealt", "deal"}, {"dug", "dig"}, {"drew", "draw"}, {"drawn", "draw"},
        {"drank", "drink"}, {"drunk", "drink"}, {"drove", "drive"}, {"driven", "drive"},
        {"ate", "eat"}, {"eaten", "eat"}, {"fell", "fall"}, {"fallen", "fall"},
        {"fed", "feed"}, {"felt", "feel"}, {"fought", "fight"}, {"found", "find"},
        {"flew", "fly"}, {"flown", "fly"}, {"forbade", "forbid"}, {"forbidden", "forbid"},
        {"forgot", "forget"}, {"forgotten", "forget"}, {"forgave", "forgive"}, {"forgiven", "forgive"},
        {"froze", "freeze"}, {"frozen", "freeze"}, {"got", "get"}, {"gotten", "get"},
        {"gave", "give"}, {"given", "give"}, {"grew", "grow"}, {"grown", "grow"},
        {"hung", "hang"}, {"heard", "hear"}, {"hid", "hide"}, {"hidden", "hide"},
        {"held", "hold"}, {"kept", "keep"}, {"knew", "know"}, {"known", "know"},
        {"laid", "lay"}, {"led", "lead"}, {"left", "leave"}, {"lent", "lend"},
        {"lay", "lie"}, {"lain", "lie"}, {"lit", "light"}, {"lost", "lose"},
        {"made", "make"}, {"meant", "mean"}, {"met", "meet"}, {"paid", "pay"},
        {"rode", "ride"}, {"ridden", "ride"}, {"rang", "ring"}, {"rung", "ring"},
        {"rose", "rise"}, {"risen", "rise"}, {"ran", "run"}, {"said", "say"},
        {"sold", "sell"}, {"sent", "send"}, {"shook", "shake"}, {"shaken", "shake"},
        {"shone", "shine"}, {"shot", "shoot"}, {"showed", "show"}, {"shown", "show"},
        {"shrank", "shrink"}, {"shrunk", "shrink"}, {"sang", "sing"}, {"sung", "sing"},
        {"sank", "sink"}, {"sunk", "sink"}, {"sat", "sit"}, {"slept", "sleep"},
        {"slid", "slide"}, {"spoke", "speak"}, {"spoken", "speak"}, {"spent", "spend"},
        {"spun", "spin"}, {"stood", "stand"}, {"stole", "steal"}, {"stolen", "steal"},
        {"stuck", "stick"}, {"stung", "sting"}, {"struck", "strike"}, {"swore", "swear"}, {"sworn", "swear"},
        {"swept", "sweep"}, {"swam", "swim"}, {"swum", "swim"}, {"swung", "swing"},
        {"took", "take"}, {"taken", "take"}, {"taught", "teach"}, {"tore", "tear"}, {"torn", "tear"},
        {"told", "tell"}, {"thought", "think"}, {"threw", "throw"}, {"thrown", "throw"},
        {"understood", "understand"}, {"woke", "wake"}, {"woken", "wake"},
        {"wore", "wear"}, {"worn", "wear"}, {"won", "win"}, {"wound", "wind"},
        {"wrote", "write"}, {"written", "write"},
        // Irregular nouns
        {"men", "man"}, {"women", "woman"}, {"children", "child"}, {"teeth", "tooth"},
        {"feet", "foot"}, {"mice", "mouse"}, {"geese", "goose"}, {"oxen", "ox"},
        {"people", "person"}, {"leaves", "leaf"}, {"knives", "knife"}, {"wives", "wife"},
        {"lives", "life"}, {"wolves", "wolf"}, {"thieves", "thief"}, {"halves", "half"},
        {"shelves", "shelf"}, {"loaves", "loaf"}, {"calves", "calf"}, {"elves", "elf"},
        {"cacti", "cactus"}, {"fungi", "fungus"}, {"nuclei", "nucleus"}, {"syllabi", "syllabus"},
        {"analyses", "analysis"}, {"bases", "basis"}, {"crises", "crisis"}, {"theses", "thesis"},
        {"phenomena", "phenomenon"}, {"criteria", "criterion"}, {"data", "datum"},
        {"indices", "index"}, {"matrices", "matrix"}, {"appendices", "appendix"},
        // Irregular comparatives/superlatives
        {"better", "good"}, {"best", "good"}, {"worse", "bad"}, {"worst", "bad"},
        {"further", "far"}, {"furthest", "far"}, {"farther", "far"}, {"farthest", "far"},
        {"less", "little"}, {"least", "little"}, {"more", "much"}, {"most", "much"},
        {"elder", "old"}, {"eldest", "old"}
    };
    return kMap;
}

} // namespace

std::vector<std::string> generateLemmaCandidates(const std::string& rawWord) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    auto add = [&](const std::string& s) {
        if (s.empty()) return;
        if (seen.insert(s).second) out.push_back(s);
    };

    std::string w = toLowerAscii(trimAscii(rawWord));
    if (w.empty()) return out;

    add(w);

    // Contraction base strip
    size_t apos = w.find('\'');
    if (apos != std::string::npos && apos > 0) {
        if (w == "won't") add("will");
        else if (w == "can't") add("can");
        else if (w == "shan't") add("shall");
        else if (w.size() > 3 && w.substr(w.size() - 3) == "n't") {
            add(w.substr(0, w.size() - 3));
        } else {
            add(w.substr(0, apos));
        }
    }

    // Irregular lookup
    const auto& irr = irregularTable();
    auto it = irr.find(w);
    if (it != irr.end()) {
        add(it->second);
    }

    const size_t n = w.size();
    auto endsWith = [&](const char* suf) -> bool {
        size_t sl = std::strlen(suf);
        return n > sl && w.compare(n - sl, sl, suf) == 0;
    };

    // -ies -> -y (studies -> study)
    if (endsWith("ies") && n > 4) {
        add(w.substr(0, n - 3) + "y");
    }
    // -ied -> -y (carried -> carry)
    if (endsWith("ied") && n > 4) {
        add(w.substr(0, n - 3) + "y");
    }
    // -ier / -iest -> -y (happier -> happy)
    if (endsWith("ier") && n > 4) add(w.substr(0, n - 3) + "y");
    if (endsWith("iest") && n > 5) add(w.substr(0, n - 4) + "y");

    // -ves -> -f / -fe
    if (endsWith("ves") && n > 4) {
        add(w.substr(0, n - 3) + "f");
        add(w.substr(0, n - 3) + "fe");
    }

    // -ing (running -> run, making -> make, playing -> play, dying -> die)
    if (endsWith("ing") && n > 4) {
        std::string stem = w.substr(0, n - 3);
        if (stem.size() >= 2 && stem.back() == 'y') {
            add(stem.substr(0, stem.size() - 1) + "ie");
        }
        add(stem);
        add(stem + "e");
        if (stem.size() >= 3 && stem[stem.size() - 1] == stem[stem.size() - 2] &&
            !isVowel(stem.back())) {
            add(stem.substr(0, stem.size() - 1));
        }
    }

    // -ed (stopped -> stop, loved -> love, walked -> walk)
    if (endsWith("ed") && n > 3) {
        std::string stem = w.substr(0, n - 2);
        add(stem);
        add(stem + "e");
        if (stem.size() >= 3 && stem[stem.size() - 1] == stem[stem.size() - 2] &&
            !isVowel(stem.back())) {
            add(stem.substr(0, stem.size() - 1));
        }
    }

    // -es (boxes -> box, watches -> watch, goes -> go)
    if (endsWith("es") && n > 3) {
        add(w.substr(0, n - 2));
        add(w.substr(0, n - 1));
    }

    // -s (cats -> cat)
    if (endsWith("s") && n > 2 && w[n - 2] != 's' && w[n - 2] != 'u') {
        add(w.substr(0, n - 1));
    }

    // -er / -est (bigger -> big, faster -> fast, nicer -> nice)
    if (endsWith("er") && n > 4) {
        std::string stem = w.substr(0, n - 2);
        add(stem);
        add(stem + "e");
        if (stem.size() >= 3 && stem[stem.size() - 1] == stem[stem.size() - 2] && !isVowel(stem.back())) {
            add(stem.substr(0, stem.size() - 1));
        }
    }
    if (endsWith("est") && n > 5) {
        std::string stem = w.substr(0, n - 3);
        add(stem);
        add(stem + "e");
        if (stem.size() >= 3 && stem[stem.size() - 1] == stem[stem.size() - 2] && !isVowel(stem.back())) {
            add(stem.substr(0, stem.size() - 1));
        }
    }

    // -ly (quickly -> quick, happily -> happy)
    if (endsWith("ily") && n > 5) {
        add(w.substr(0, n - 3) + "y");
    } else if (endsWith("ly") && n > 4) {
        add(w.substr(0, n - 2));
    }

    return out;
}

} // namespace hoverdict
