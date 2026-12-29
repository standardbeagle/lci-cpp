#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <nlohmann/json_fwd.hpp>

#include <lci/analysis/code_similarity.h>
#include <lci/analysis/naming_analyzer.h>
#include <lci/git/provider.h>
#include <lci/git/types.h>
#include <lci/indexing/master_index.h>

namespace lci {
namespace git {

// ============================================================================
// Free utility functions (testable)
// ============================================================================

// normalize_code_content / code_token_set / token_set_similarity /
// code_structural_similarity moved to lci/analysis/code_similarity.h so the
// corpus-wide clone detector shares them without depending on git headers;
// unqualified callers in lci::git still resolve them via the parent
// namespace.

/// Filters a corpus-wide NamingReport down to findings involving the changed
/// symbols (matched by name). This is the git naming focus: the report-side
/// NamingAnalyzer signals (synonym splits, ambiguous names, vague names,
/// vocabulary outliers) replace the bespoke fuzzy similar-name and
/// abbreviation-table checks, which overlapped them at lower precision.
void naming_findings_from_report(const NamingReport& report,
                                 const std::vector<const SymbolInfo*>& changed,
                                 std::vector<NamingFinding>& out);

/// Extracts the source text for a symbol from file content (1-based lines).
std::string extract_symbol_content(std::string_view content,
                                   int start_line, int end_line);

/// Checks if a file has a supported source extension for analysis.
bool is_analysis_supported_file(std::string_view path);

nlohmann::json naming_to_json(const NamingFinding& finding,
                              const std::string& project_root);

/// Serializes an AnalysisReport to the canonical JSON shape used by the
/// HTTP /git-analyze endpoint and the MCP git_analysis tool. All
/// `file_path` values are normalized to relative-to-project-root so the
/// caller doesn't see a mix of absolute paths (from the index) and
/// relative paths (from the git changed-files iterator).
nlohmann::json report_to_json(const AnalysisReport& report,
                              const std::string& project_root);

/// Lexically normalizes an absolute path to relative-to-project-root (the
/// serializer's canonical path form). Relative paths pass through with
/// separators normalized to '/'. Exposed so the analyzer can compare index
/// paths (absolute) against git diff paths (repo-relative) in one form.
std::string normalize_rel(const std::string& p,
                          const std::string& project_root);

/// Maps index file paths (spelled under the project root) to the
/// repo-relative paths git diffs, git log and ScopeSet carry. Index paths use
/// the PROJECT root's spelling while Provider::repo_root() has symlinks
/// resolved (macOS: /var/folders -> /private/var/folders), so stripping with
/// the git root silently fails on a symlinked checkout. The mapper strips the
/// project root (an exact prefix by construction), then re-anchors under the
/// git root when the project root is a subdirectory of the repo. Every join
/// of index paths against git paths goes through this one key.
class RepoPathMapper {
  public:
    RepoPathMapper(std::string project_root, std::string repo_root);

    /// Repo-relative path for `index_path`; "" for an empty input. A path
    /// outside both roots stays as normalize_rel leaves it.
    std::string to_repo_rel(const std::string& index_path) const;

    /// The project root relative to the repo root; "" when the project is
    /// the repo root (or lies outside it).
    const std::string& repo_prefix() const { return repo_prefix_; }

  private:
    std::string project_root_;
    std::string repo_root_;
    std::string repo_prefix_;  // project root relative to the repo, or ""
};

// ============================================================================
// Analyzer
// ============================================================================

/// Performs git change analysis comparing new code against an existing index.
/// Ported from Go: internal/git/analyzer.go
class Analyzer {
  public:
    Analyzer(Provider& provider, MasterIndex& index);

    /// Runs complete change analysis for the given parameters.
    /// Returns true on success and fills `out` with the report.
    bool analyze(const AnalysisParams& params, AnalysisReport& out);

  private:
    Provider& provider_;
    MasterIndex& index_;

    /// Extracts symbols from every readable changed file. `skipped_out`
    /// receives the count of files whose content could not be read.
    /// `post_names_out` receives, per changed path, the function/method names
    /// present at the target ref. Files whose content is unreadable or whose
    /// symbol set cannot be enumerated are absent from the map, so the
    /// deleted-symbol diff can tell "no symbols" apart from "not measured".
    bool parse_changed_files(
        const std::vector<ChangedFile>& files, const AnalysisParams& params,
        std::vector<SymbolInfo>& out, int& skipped_out,
        absl::flat_hash_map<std::string, absl::flat_hash_set<std::string>>&
            post_names_out);

    /// Snapshots the indexed function/method symbols. `with_content` gates
    /// the per-symbol body extraction — only the duplicate finder reads
    /// content, and copying every function body on every request was the
    /// dominant cost when duplicates were not in focus.
    void get_existing_symbols(bool with_content, std::vector<SymbolInfo>& out);

    void find_duplicates(const std::vector<SymbolInfo>& new_symbols,
                         const std::vector<SymbolInfo>& existing_symbols,
                         const AnalysisParams& params,
                         std::vector<DuplicateFinding>& out);

    void check_naming(const std::vector<SymbolInfo>& new_symbols,
                      const AnalysisParams& params,
                      std::vector<NamingFinding>& out);

    void check_metrics(const std::vector<SymbolInfo>& new_symbols,
                       const std::vector<SymbolInfo>& existing_symbols,
                       const AnalysisParams& params,
                       std::vector<MetricsFinding>& out);

    void build_report(const std::vector<ChangedFile>& files,
                      int symbols_modified, int symbols_added,
                      int symbols_deleted,
                      std::vector<DuplicateFinding>& duplicates,
                      std::vector<NamingFinding>& naming_issues,
                      std::vector<MetricsFinding>& metrics_issues,
                      const AnalysisParams& params,
                      int64_t elapsed_ms, int skipped_unreadable,
                      AnalysisReport& out);

    void empty_report(const AnalysisParams& params, int64_t elapsed_ms,
                      AnalysisReport& out);

    /// Names of function/method symbols in `content` for `path`, using the
    /// same extractor and filters as parse_changed_files. Returns false when
    /// the file cannot be parsed, so callers never treat an unparsed file as
    /// "zero symbols" — which would fabricate a full-file deletion.
    bool extract_symbol_names(std::string_view content, std::string_view path,
                              absl::flat_hash_set<std::string>& out);
};

}  // namespace git
}  // namespace lci
