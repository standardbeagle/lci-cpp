#pragma once

#include <optional>
#include <string_view>
#include <vector>

#include <lci/core/reference_tracker.h>

namespace lci {

/// What a file outline lists. One selection for the /browse-file endpoint
/// (CLI `lci browse`) and the MCP `browse_file` tool, so that the two cannot
/// disagree on what they show or leave out.
struct FileOutlineQuery {
    std::vector<SymbolType> kinds;  // empty = all kinds
    std::optional<bool> exported;
    /// Variables, constants and parameters inside functions. Left out by
    /// default: they bury the outline of what the file declares.
    bool include_locals{};
    /// line (default, and for an unknown key), name, type, complexity, refs.
    std::string_view sort;
};

struct FileOutline {
    /// Every match, sorted and not capped: the caller caps it and has to say
    /// how many it dropped. Points into the pinned snapshot.
    std::vector<const EnhancedSymbol*> symbols;
    /// Matches left out only because they are local to a function.
    int locals_left_out{};
};

FileOutline build_file_outline(
    const std::vector<ReferenceTracker::Snapshot::SymbolHandle>& file_symbols,
    const FileOutlineQuery& query);

}  // namespace lci
