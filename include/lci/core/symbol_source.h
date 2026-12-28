#pragma once

#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include <lci/symbol.h>

namespace lci {

class MasterIndex;

/// Adds the first lines of a symbol's body to its answer, as `source_excerpt`
/// with a `source_hint`. Nothing when the index does not hold the content.
void attach_source_excerpt(nlohmann::json& answer, const EnhancedSymbol& sym,
                           const MasterIndex& index);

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

/// One word for a shell, whatever is in it.
std::string shell_quoted(std::string_view text);

}  // namespace lci
