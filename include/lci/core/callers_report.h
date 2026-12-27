#pragma once

#include <functional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include <lci/core/reference_tracker.h>

namespace lci {

/// Builds the shared callers-of JSON report consumed by the /callers HTTP
/// endpoint (CLI `lci callers`) and the MCP `callers` tool. One builder so
/// the two surfaces cannot drift.
///
/// Shape:
///   {
///     "symbol": "<name>",
///     "definitions": [{"name","type","file_path","line"}...],
///     "callers": [{"caller","caller_type","file_path","line",
///                  "call_lines":[...], "call_count":N}...],
///     "total_callers": N, "total_call_sites": N, "truncated": bool,
///     "summary": "<one line that counts every kind of site>",
///     "dynamic_call_sites":    [{"caller","file_path","line"}...],
///     "dynamic_certainty": "probable" | "possible",
///     "unresolved_call_sites": [{"caller","file_path","line"}...],
///     "other_language_call_sites": N
///   }
/// `callers` groups confirmed sites by enclosing symbol, sorted by
/// (file_path, line) — deterministic across machines. Dynamic/unresolved
/// sites are listed separately and NEVER counted among confirmed callers
/// (consistent with the dynamic-dispatch marking in code_insight).
/// `total_callers` and `total_call_sites` count the confirmed ones only, so 0
/// there does not mean unused: `summary` says what else was found. A dynamic
/// site is "probable" when the index holds one implementation of the name and
/// "possible" when several share it.
/// Sites that only share the name with a definition in another language
/// family are counted in `other_language_call_sites` and not listed.
/// `max_callers` caps the confirmed caller groups (clamped to >= 1; every
/// surface already clamps into [1,1000], so there is no unlimited mode);
/// dynamic/unresolved lists are capped at the same bound.
/// `path_of` maps a FileID to the path to emit (typically root-relative).
nlohmann::json build_callers_report(
    const ReferenceTracker::Snapshot& snap, std::string_view name,
    int max_callers, const std::function<std::string(FileID)>& path_of);

/// Call sites that may call a symbol although no resolved edge says so.
struct UnattributedCalls {
    int dynamic{};
    int unresolved{};
    /// Every dynamic site can only mean this one implementation.
    bool probable{};
};

/// The counts of build_callers_report for `name`, for reports that show the
/// number of references to a symbol. One scan of all references per call.
UnattributedCalls count_unattributed_calls(
    const ReferenceTracker::Snapshot& snap, std::string_view name,
    const std::function<std::string(FileID)>& path_of);

}  // namespace lci
