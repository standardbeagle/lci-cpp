#pragma once

#include <string_view>

namespace lci {

/// True when two texts differ at most in how their lines end: git stores "\n"
/// for what a checkout on Windows writes as "\r\n".
inline bool same_lines(std::string_view a, std::string_view b) {
    if (a == b) return true;
    const auto at_line_end = [](std::string_view text, size_t i) {
        return i + 1 < text.size() && text[i] == '\r' && text[i + 1] == '\n';
    };
    size_t i = 0;
    size_t j = 0;
    for (;; ++i, ++j) {
        if (at_line_end(a, i)) ++i;
        if (at_line_end(b, j)) ++j;
        if (i == a.size() || j == b.size()) break;
        if (a[i] != b[j]) return false;
    }
    return i == a.size() && j == b.size();
}

}  // namespace lci
