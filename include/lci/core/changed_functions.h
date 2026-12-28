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
    /// Files that differ, but in no function.
    std::vector<std::string> other_files;
};

/// Compares two indexes of the same root, by the text of each function. One
/// that only moved within its file has not changed.
ChangedFunctions changed_functions(const MasterIndex& before,
                                   const MasterIndex& after);

}  // namespace lci
