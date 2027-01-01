#pragma once

#include <string>
#include <vector>

namespace lci {

class MasterIndex;

/// A function that one of two indexes has and the other has not, or has with
/// another body.
struct ChangedFunction {
    enum class Kind { Added, Changed, Removed };
    Kind kind{};
    std::string file;  // relative to the root
    std::string name;  // with its type: `Mover.Move`
    int line{};        // in the later index; in the earlier one when removed
    int lines_before{};
    int lines_after{};
};

struct ChangedFunctions {
    std::vector<ChangedFunction> functions;  // by file and line
    /// Files that differ outside of the functions the index knows.
    std::vector<std::string> other_files;
    struct NotCompared {
        std::string file;  // or a submodule or symbolic link
        std::string reason;
    };
    /// Files that differ, but one index cannot say which functions they have;
    /// and files whose text on the disk is not the one in the later index, so
    /// that it cannot say whether they differ (`not_up_to_date`, or
    /// `unreadable` when the disk does not give the text).
    std::vector<NotCompared> not_compared;
};

/// Compares two indexes of the same root, by the text of each function. One
/// that only moved within its file has not changed, nor has one whose lines
/// end in another way. Nothing in a submodule or behind a symbolic link on the
/// disk counts as added: no commit has those files. When `after` is of the
/// disk, this reads every file again, to find those the watcher has not got to.
/// Reads `after` in one generation.
ChangedFunctions changed_functions(const MasterIndex& before,
                                   const MasterIndex& after);

}  // namespace lci
