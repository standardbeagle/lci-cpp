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
        std::string file;  // or the directory of a submodule
        std::string reason;
    };
    /// Files that differ, but one index cannot say which functions they have.
    std::vector<NotCompared> not_compared;
};

/// Compares two indexes of the same root, by the text of each function. One
/// that only moved within its file has not changed, nor has one whose lines
/// end in another way. Nothing below `submodules`, directories relative to
/// the root that `before` cannot know, counts as added.
ChangedFunctions changed_functions(
    const MasterIndex& before, const MasterIndex& after,
    const std::vector<std::string>& submodules = {});

}  // namespace lci
