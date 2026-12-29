#pragma once

// The one definition of a git change-analysis request, shared by MCP
// git_analysis, code_insight (git_analyze, git_hotspots, analysis=impact),
// HTTP POST /git-analyze and `lci git-analyze`. A value a surface cannot
// honour is an error that names what it accepts, never a silent default.

#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include <lci/git/frequency_analyzer.h>
#include <lci/git/types.h>

namespace lci {
namespace git {

class Provider;

/// Reads `scope`, `base_ref` and `target_ref` into `out`; its other fields are
/// untouched. No scope means `absent`; an empty ref is unset. Errors: a
/// non-string value, an unknown scope, a ref on a scope that takes none
/// (staged and wip take no refs, commit takes no target_ref), range without
/// base_ref, or a ref that is not a safe git revision.
bool parse_change_scope(const nlohmann::json& request, AnalysisScope absent,
                        AnalysisParams& out, std::string& error);

/// parse_change_scope (absent: staged) plus `focus` (array of duplicates,
/// naming, metrics, words, all), `similarity_threshold` (number in [0, 1]) and
/// `max_findings` (integer >= 1). Starts from AnalysisParams::defaults().
bool parse_analysis_request(const nlohmann::json& request, AnalysisParams& out,
                            std::string& error);

/// Hotspot (churn) request: `time_window` (any spelling try_parse_time_window
/// knows, default 30d) and `file_pattern`. Starts from
/// ChangeFrequencyParams::defaults().
bool parse_hotspots_request(const nlohmann::json& request,
                            ChangeFrequencyParams& out, std::string& error);

/// Whether the project root can be analyzed as a git checkout. A root that is
/// not one is an absent precondition, not an error: surfaces answer
/// available=false with `reason`.
struct RepositoryCheck {
    bool available{};
    // The root is untracked inside an enclosing repository.
    bool nested{};
    std::string reason;
};

/// Opens the repository containing `project_root` into `out`. create()
/// resolves upward, so an untracked root inside some outer repository would
/// silently describe that one; a tracked monorepo subdirectory stays
/// analyzable.
RepositoryCheck open_repository(const std::string& project_root, Provider& out);

}  // namespace git
}  // namespace lci
