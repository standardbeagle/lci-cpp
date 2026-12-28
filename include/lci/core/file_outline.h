#pragma once

#include <optional>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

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

class MasterIndex;

/// What an outline of the file cannot list, so that it can say so.
struct FileGaps {
    /// Why the index cannot say which symbols the file has: `oversize`,
    /// `minified_bundle` or `unsupported_grammar`. Empty when it can.
    std::string_view symbols_unknown;
    /// C and C++ prototypes and classes (`class Edge;`) and the overload
    /// signatures of TypeScript. The index has no symbol for them.
    int declarations_without_body{};
    /// Parts the grammar could not read, such as a signature cut in two by
    /// `#if`. The symbols in and around them can be missing.
    int unread_parts{};
    int first_unread_line{};
};

FileGaps find_file_gaps(const MasterIndex& index, FileID file_id);

/// The same for a text; `extension` is that of its file, with the dot.
FileGaps find_text_gaps(std::string_view content, std::string_view extension);

/// The gaps there are, as fields of an answer.
void add_file_gaps(nlohmann::json& answer, const FileGaps& gaps);

/// Counts over every symbol of a file, whatever the outline leaves out.
struct FileOutlineStats {
    int symbols{};
    int functions{};
    int types{};
    int exported{};
    int max_complexity{};
    /// Mean over the functions that have a complexity; nothing without one.
    std::optional<double> avg_complexity;
};

FileOutlineStats file_outline_stats(
    const std::vector<ReferenceTracker::Snapshot::SymbolHandle>& file_symbols);

}  // namespace lci
