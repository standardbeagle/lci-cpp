#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <lci/core/reference_tracker.h>

namespace lci {

class MasterIndex;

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

/// `*` stands for any run of characters, '/' included, and `?` for one.
bool wildcard_match(std::string_view str, std::string_view pat);

/// `file` filter match: a pattern with a wildcard goes to wildcard_match. A
/// plain name matches the whole path, its last part, or its end after a '/'.
/// Runs per file on the list_symbols read path and does not allocate.
bool path_matches_glob(std::string_view path, std::string_view pattern);

/// The glob of `lci symbols --file` for one name: `*` stands for any run of
/// characters and `?` for one, neither for a '/'. `[` is an ordinary character.
bool glob_match_segment(std::string_view pattern, std::string_view text);

/// The same for a file: its whole path or its last part. `file_glob` of
/// /list-symbols. Unlike path_matches_glob, `src/*.c` leaves out `src/a/b.c`.
/// Runs per file on the read path and does not allocate.
bool glob_match_path_or_basename(std::string_view pattern,
                                 std::string_view path);

/// The error for a file that the index does not have. One that is on disk was
/// left out, which is not the same as not being there.
std::string why_not_indexed(const std::string& root, const std::string& asked);
/// The same for a commit, named as the caller did.
std::string not_in_commit(std::string_view asked, const std::string& at);

/// Nothing when there is no candidate.
std::optional<FileChoice> choose_file(std::vector<FileCandidate> candidates);

/// The indexed file that `asked` (with '/' between its parts) names: a whole
/// path, absolute or from the root, else the end of one, else, where the
/// caller takes them, a pattern with wildcards. Paths come out absolute.
std::optional<FileChoice> find_indexed_file(const MasterIndex& index,
                                            std::string_view asked,
                                            bool wildcards);

}  // namespace lci
