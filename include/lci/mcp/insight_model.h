#pragma once

// The data model behind the code_insight report, separated from its LCF
// renderer (insight_sections.h) so a second renderer — the JSON routes the
// index server exposes to third-party clients (`POST /summary`,
// `POST /modules`, include/lci/server/insight_api.h) — reads the SAME numbers
// the LCF report prints. A census, an entry-point ranking or an import edge is
// computed here exactly once; the renderers only lay it out.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <nlohmann/json.hpp>

#include <lci/analysis/codebase_intelligence_types.h>
#include <lci/path_classifier.h>
#include <lci/types.h>

namespace lci {

class MasterIndex;

namespace mcp {
namespace insight {

/// Files excluded from analysis under one attribute, with where they live.
struct ExcludedAttr {
    int files{};
    // Top-level directory -> file count, so the summary can name where the
    // excluded code lives instead of only how much of it there is.
    absl::flat_hash_map<std::string, int> dirs;
};

// -- Attribute scope ----------------------------------------------------------

/// Which file attributes an analysis run covers. The default is the shipping
/// answer: every attribute that activates Analysis. The `attributes`
/// parameter overrides it — "all" for the whole corpus, or an explicit list
/// of attribute names when a question really is about the tests or the
/// benchmark harness. (Not "scope": git_analyze already owns that parameter
/// name for staged/unstaged, and one word must mean one thing.)
struct AttributeScope {
    std::string label;          // echoed in the LCF header / JSON reply
    std::vector<bool> allowed;  // indexed by PathAttrId

    bool allows(PathAttrId id) const {
        size_t i = static_cast<size_t>(id);
        return i < allowed.size() && allowed[i];
    }
};

/// Parses `params["attributes"]` (absent/null, "shipping", "all", one name,
/// or a list of names). Returns false and fills `error` when a named
/// attribute does not exist in this project's registry — silently analyzing a
/// different set than the caller asked for is worse than refusing.
bool parse_attribute_scope(const nlohmann::json& params,
                           const PathAttrRegistry& registry,
                           AttributeScope& out, std::string& error);

/// Symbol-bearing files segmented by attribute: `analyzed` holds the files
/// the scope admits, everything else is counted per attribute (WITH the
/// directories it came from) so an exclusion is labeled, never silent.
struct GatheredCorpus {
    std::vector<FileSymbolData> analyzed;
    // Files WITH symbols excluded from analysis, indexed by PathAttrId.
    std::vector<ExcludedAttr> excluded;
    int excluded_total() const {
        int n = 0;
        for (const auto& e : excluded) n += e.files;
        return n;
    }
};

/// An indexed file as the report walks it.
struct IndexedFile {
    std::string path;
    FileID id{};
};

/// Every indexed file in path order. The index keeps its files in a hash map,
/// whose order differs from process to process, and sections built from a walk
/// of it (the call graph and its communities above all) would differ with it.
std::vector<IndexedFile> indexed_files_by_path(const MasterIndex& indexer);

/// Gathers FileSymbolData from the live index under `scope`, in path order. Files with no
/// symbols are skipped. `include_path`, when set, is a predicate over the
/// index path: files it rejects are neither analyzed nor counted as excluded
/// (the subtree filter of the JSON routes).
GatheredCorpus gather_file_symbol_data(
    MasterIndex& indexer, const AttributeScope& scope,
    const std::function<bool(std::string_view)>& include_path = {});

// -- SUMMARY census -----------------------------------------------------------

struct LanguageCount {
    std::string name;  // canonical language id (language_map.h to_string)
    int files{};
    int64_t loc{};     // physical lines; 0 when no line counter was supplied
};

/// The size/shape numbers == SUMMARY == prints. Two populations meet here and
/// stay distinguishable: file_count/dirs/depth describe the whole indexed
/// path set, analyzed/symbols/languages only what the attribute scope covers.
struct SummaryCensus {
    int file_count{};    // every indexed file (caller-supplied)
    int analyzed{};      // symbol-bearing files in scope
    int symbol_count{};  // caller-supplied
    int dirs{};          // root + every ancestor directory of file_paths
    int depth{};         // deepest '/' count below the root
    // Files with no canonical language are not counted. Sorted by files
    // descending, then name ascending (deterministic).
    std::vector<LanguageCount> languages;
};

/// `loc_of`, when set, supplies a file's line count for LanguageCount::loc.
SummaryCensus compute_summary_census(
    const std::vector<FileSymbolData>& files,
    const std::vector<std::string>& file_paths, std::string_view project_root,
    int file_count, int symbol_count,
    const std::function<int64_t(const FileSymbolData&)>& loc_of = {});

// -- ENTRY POINTS ranking -----------------------------------------------------

/// The engine's entry-point list after the report's display rules: Go
/// `internal/` APIs dropped, mains split out as binaries, pinned and
/// distinctively named exports seated first. Pointers alias the source list.
struct RankedEntryPoints {
    std::string confidence;  // "annotated" | "framework" | "heuristic"
    std::vector<const EntryPointDef*> apis;
    std::vector<const EntryPointDef*> mains;
};

inline constexpr size_t kShownApiEntryPoints = 12;
inline constexpr size_t kShownBinaryEntryPoints = 5;

RankedEntryPoints rank_entry_points(const EntryPointsList& ep);

// -- Import graph -------------------------------------------------------------

/// One resolved package-to-package import dependency. Packages are
/// directories relative to the project root ("(root)" for root-level files,
/// CouplingAnalyzer::get_package_name). `weight` = number of import bindings
/// in `from`'s files that resolve to `to`. Self-imports are never edges.
struct PackageImportEdge {
    std::string from;
    std::string to;
    int weight{};
};

/// Resolves every analyzed file's imports to the analyzed packages they name
/// (suffix match, PHP PSR-4, Go module identity, PHP/JS segment peeling).
/// Sorted by (from, to).
std::vector<PackageImportEdge> compute_import_edges(
    MasterIndex& indexer, const std::vector<FileSymbolData>& files,
    std::string_view project_root);

struct ImportDeps {
    // target package -> distinct importing packages
    absl::flat_hash_map<std::string, absl::flat_hash_set<std::string>> in;
    // source package -> distinct imported packages
    absl::flat_hash_map<std::string, absl::flat_hash_set<std::string>> out;
    // Circular package dependencies (SCCs of the import graph, size >= 2),
    // members sorted, largest first. Import cycles are the fallow-class
    // finding call-graph CYCLES cannot see: mutual imports couple whole
    // packages even when no call edge closes a loop.
    std::vector<std::vector<std::string>> cycles;
};

/// == DEPENDENCIES == aggregation of compute_import_edges.
ImportDeps compute_import_dependencies(MasterIndex& indexer,
                                       const std::vector<FileSymbolData>& files,
                                       std::string_view project_root);

}  // namespace insight
}  // namespace mcp
}  // namespace lci
