#pragma once

// Whether the stores of one index generation agree with each other: the file
// snapshot (path <-> FileID) and the ReferenceTracker snapshot (symbols,
// references, lists of references, totals). Behind POST /validate and
// `lci debug validate`.
//
// Each check counts what it looked at and what it found broken, so a pass
// says how much was examined.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <lci/core/reference_tracker.h>

namespace lci {

struct FileSnapshot;

struct IndexConsistencyCheck {
    std::string name;
    int64_t checked{};
    int64_t violations{};
};

struct IndexConsistencyReport {
    /// How many violations `samples` spells out.
    static constexpr size_t kMaxViolationSamples = 50;

    std::vector<IndexConsistencyCheck> checks;
    std::vector<std::string> samples;

    int64_t total_violations() const {
        int64_t total = 0;
        for (const auto& check : checks) total += check.violations;
        return total;
    }
};

/// Runs every check. `files` and `refs` must be of one generation
/// (MasterIndex::check_consistency sees to that). Reads only its arguments.
IndexConsistencyReport check_index_consistency(
    const FileSnapshot& files, const ReferenceTracker::Snapshot& refs);

}  // namespace lci
