#pragma once

#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include <lci/core/reference_tracker.h>
#include <lci/symbol.h>

namespace lci {

class MasterIndex;

/// Adds the first lines of a symbol's body to its answer, as `source_excerpt`
/// with a `source_hint`. Nothing when the index does not hold the content.
void attach_source_excerpt(nlohmann::json& answer, const EnhancedSymbol& sym,
                           const MasterIndex& index);

struct ElementSource {
    std::string text;
    int lines_left_out{};
    bool stale{};  // The file has changed since it was indexed.
};
/// The code of one symbol with the comment and attributes above it, at most
/// `max_lines` lines of it. `compare_with_disk` reads the file for `stale`;
/// without it the disk is read only for contents that the index let go of.
ElementSource element_source(const MasterIndex& index,
                             const EnhancedSymbol& sym, int max_lines,
                             bool compare_with_disk = true);

/// Lines that one target of show_source gets when nothing else is asked for.
inline constexpr int kShowMaxLines = 200;

struct ShownSource {
    /// The answer as an agent reads it: a header line per piece of code, with
    /// its file and lines, then the code as it is in the file, with LF line
    /// ends. A number before each line would cost a seventh more. Whatever is
    /// left out is named in it with the command that shows it.
    std::string text;
    /// The targets that named nothing; `text` says why.
    std::vector<std::string> not_found;
    /// How many targets were asked for; blank ones do not count.
    size_t asked{};
};

/// The code behind each target (or comma list of them), with the comment and
/// attributes above it:
///   Name, Type.Name, Type::Name   every definition of the name
///   path/File.cs:Name             those in this file
///   path/File.cs:120-180          these lines and the functions they touch
/// A target gets at most `max_lines` lines. A longer definition answers with
/// its head and an outline of the rest. `at` is the commit, as the caller
/// named it, that `index` holds; the commands in the answer repeat it.
ShownSource show_source(const MasterIndex& index,
                        const std::vector<std::string>& targets,
                        int max_lines = kShowMaxLines,
                        const std::string& at = {});

struct NamedElements {
    std::vector<ReferenceTracker::Snapshot::SymbolHandle> elements;
    std::vector<std::string> not_found;
    std::string why;  // One line for each target that named nothing.
    size_t asked{};
};
/// The elements behind the same targets, without their code. Lines stand for
/// the innermost elements that they touch.
NamedElements elements_named(const MasterIndex& index,
                             const std::vector<std::string>& targets,
                             const std::string& at = {});

/// One word for a shell, whatever is in it.
std::string shell_quoted(std::string_view text);

}  // namespace lci
