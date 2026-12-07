#pragma once

#include <string>
#include <vector>

namespace hoverdict {

// Returns an ordered, deduplicated list of lookup candidates for an English word
// (exact lowercase first, followed by irregular lemmas and morphological stems).
std::vector<std::string> generateLemmaCandidates(const std::string& rawWord);

} // namespace hoverdict
