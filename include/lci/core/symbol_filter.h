#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <lci/core/reference_tracker.h>

namespace lci {

/// True when `kinds` names the type; an empty list names all.
bool kind_matches(SymbolType type, const std::vector<SymbolType>& kinds);

/// Reads a comma list of kinds: every name an answer prints, the short forms
/// func, fn, cls, iface, var and const, and `type` for all kinds of types.
/// Empty for "" and "all". An unknown word sets `error`, which names it and
/// lists the known ones: ignoring it would answer with every kind.
std::vector<SymbolType> parse_symbol_kinds(std::string_view list,
                                           std::string& error);

/// Which symbols a listing asks for. One predicate for /list-symbols (CLI
/// `lci symbols`), MCP `list_symbols` and file outlines. matches() runs once
/// per indexed symbol and does not allocate.
struct SymbolFilter {
    std::vector<SymbolType> kinds;  // empty = all
    std::optional<bool> exported;
    std::string name;      // part of the name in any case; empty = all
    std::string receiver;  // the receiver type in any case; empty = all
    std::optional<int> min_complexity;
    std::optional<int> max_complexity;
    std::optional<int> min_params;
    std::optional<int> max_params;

    bool matches(const EnhancedSymbol& sym) const;
};

/// The file that a name stands for. The smallest path wins, so the answer
/// does not depend on the hash order of the index; the others are reported.
struct FileChoice {
    FileID id{};
    /// As the candidate gave it. Looking the id up again can find nothing
    /// when the file is indexed anew in between.
    std::string path;
    /// The first candidates in order, the chosen one included. Empty when
    /// there is only one.
    std::vector<std::string> ambiguous;
    size_t ambiguous_total{};
};

struct FileCandidate {
    std::string path;
    FileID id{};
};

/// True when `asked` is the whole path of the file, absolute or from the root.
/// Such a file is meant, whatever other paths end in the same words.
bool is_the_path(std::string_view path, std::string_view root,
                 std::string_view asked);

/// The error for a file that the index does not have. One that is on disk was
/// left out, which is not the same as not being there.
std::string why_not_indexed(const std::string& root, const std::string& asked);

/// Nothing when there is no candidate.
std::optional<FileChoice> choose_file(std::vector<FileCandidate> candidates);

}  // namespace lci
