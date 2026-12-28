#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace lci::cli {

/// What a shell command that only prints one file prints of it.
struct PrintedFile {
    std::string directory;  // of a leading `cd DIR &&`, else empty
    std::string path;       // as written
    int first{1};
    int last{};         // 0: to the end
    int from_end{};     // `tail -n N`: the last N lines instead
    bool numbered{};    // `cat -n`: each line behind its number and a tab
};

/// Understands cat, nl, sed -n 'A,Bp', head and tail of one named file.
/// Nothing for any other command, or one the shell would still change.
std::optional<PrintedFile> printed_file(std::string_view command);

/// Whether a session can have written to a file: its transcript has an edit
/// of it, or a shell command that names it and does more than read.
bool may_have_edited(std::string_view transcript, const std::string& path);

/// The lines first..last (1-based) as the command would print them; the
/// range is cut to the file.
struct Excerpt {
    int first{};
    int last{};
    int total{};
    std::string text;
};
Excerpt excerpt_of(std::string_view content, const PrintedFile& printed);

/// What the agent gets in place of the excerpt: the first lines when it asked
/// for a range, the outline of the rest, and how to get any of it. `outline`
/// is an answer of /browse-file for a file of the project `root`. Nothing
/// when that would not save half, or the outline tells of less than half of
/// the lines it stands for.
std::optional<std::string> shortened(const std::string& root,
                                     const std::string& path,
                                     const Excerpt& asked, bool whole_file,
                                     const nlohmann::json& outline,
                                     const std::string& saved_as);

/// `lci hook posttooluse`: reads the event on stdin and writes the shorter
/// output, or nothing at all on any doubt. Always returns 0.
int run_hook_posttooluse();

}  // namespace lci::cli
