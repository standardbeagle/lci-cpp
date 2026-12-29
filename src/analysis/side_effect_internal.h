#pragma once

// Shared by the side-effect analyzer's two passes: the AST pass
// (side_effect_analyzer.cpp) and the index pass (side_effect_propagation.cpp).

#include <cstdint>
#include <string>
#include <string_view>

#include <lci/side_effects.h>

namespace lci {

/// purity_score of a function without a found effect that calls something
/// whose effects are not known.
inline constexpr double kUnknownCallsScore = 0.8;

inline constexpr std::string_view kUnresolvedCalls = "unresolved call(s): ";

// results_ key: file:line:column. The column distinguishes functions that
// share a start line (minified JS / one-liners). The AST pass supplies the
// real start column via unified_extractor's begin_function(node start.column
// + 1), and the index pass (populate_from_index / propagate_transitive) keys
// on the same es->symbol.column, so the two passes MERGE on one exact key
// rather than falling back to a line-only or column-0 key. Callers that
// genuinely lack column information (none in the production wiring) still pass
// 0; error_handling joins through get_result(symbol.column), never a hand-built
// :0 key, so an indented or same-line function is never silently missed.
inline std::string make_result_key(std::string_view file, int line, int column) {
    std::string key(file);
    key += ':';
    key += std::to_string(line);
    key += ':';
    key += std::to_string(column);
    return key;
}

// MCP-15: one reason string naming the callee and the categories it
// contributed. Shared by end_function and populate_from_index so the
// AST-local and index-merge paths describe the same effect identically.
// `line < 0` omits the site (the index path has only callee names).
inline std::string callee_impurity_reason(std::string_view callee, uint32_t cat,
                                          int line) {
    std::string reason = "calls ";
    reason += callee;
    reason += " (";
    bool first = true;
    for (const auto& category : categories_to_strings(cat)) {
        if (!first) reason += ",";
        reason += category;
        first = false;
    }
    reason += ")";
    if (line >= 0) reason += " at line " + std::to_string(line);
    return reason;
}

}  // namespace lci
