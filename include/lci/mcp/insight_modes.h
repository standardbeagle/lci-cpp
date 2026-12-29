#pragma once

// code_insight's report builders. handle_code_insight (handlers_analysis.cpp)
// validates the request, gathers the attribute-scoped corpus once into an
// InsightContext, and calls one builder below. Each builder owns its section
// set and returns the finished LCF payload.
//
//   insight_modes.cpp     overview, unified, statistics, structure, the git
//                         modes, and the engine-backed detailed analyses
//                         (modules, layers, features, terms)
//   insight_detailed.cpp  clones, annotate, deadcode, errors, resources
//   insight_deadcode.cpp  what the deadcode report prints
//   insight_impact.cpp    impact
//   insight_security.cpp  security

#include <string>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <nlohmann/json.hpp>

#include <lci/analysis/codebase_intelligence_types.h>
#include <lci/mcp/insight_sections.h>
#include <lci/mcp/server.h>

namespace lci {

class CodebaseIntelligenceEngine;
class MasterIndex;
class SideEffectAnalyzer;
class GraphPropagator;
class SemanticAnnotator;

namespace mcp {
namespace insight {

/// Everything a builder reads, gathered once per request.
struct InsightContext {
    const nlohmann::json& params;
    CodebaseIntelligenceEngine& engine;
    MasterIndex& indexer;
    SideEffectAnalyzer* analyzer;
    GraphPropagator* propagator;
    SemanticAnnotator* sem_annotator;
    AttributeScope scope;
    const std::string& project_root;
    // `max_results`: every result list in every mode honors it; each list
    // keeps its own default length when the caller gives none.
    ListCap cap;
    int file_count{};    // every indexed file
    int symbol_count{};  // symbols in the analyzed files
    GatheredCorpus corpus;
    // Full indexed path set (symbol-less files included), in path order: the
    // dir/file census shared by SUMMARY and structure. file_attrs is parallel
    // to file_paths and carries the index-time PathClassifier attribute.
    std::vector<std::string> file_paths;
    std::vector<PathAttrId> file_attrs;

    const std::vector<FileSymbolData>& files() const {
        return corpus.analyzed;
    }
};

/// Purity tally from the live SideEffectAnalyzer, restricted to
/// `allowed_paths` (the analysis scope) when non-null.
PuritySummary tally_purity(
    SideEffectAnalyzer* analyzer,
    const absl::flat_hash_set<std::string_view>* allowed_paths = nullptr);

// -- insight_modes.cpp --------------------------------------------------------
ToolResult build_overview_report(const InsightContext& ctx);
ToolResult build_unified_report(const InsightContext& ctx);
ToolResult build_statistics_report(const InsightContext& ctx);
ToolResult build_structure_report(const InsightContext& ctx);
/// mode = git_analyze | git_hotspots.
ToolResult build_git_report(const InsightContext& ctx, const std::string& mode);
/// analysis = modules | layers | features | terms.
ToolResult build_engine_detailed_report(const InsightContext& ctx,
                                        const std::string& detailed_mode);

// -- insight_detailed.cpp -----------------------------------------------------
ToolResult build_clones_report(const InsightContext& ctx);
ToolResult build_annotate_report(const InsightContext& ctx);
ToolResult build_deadcode_report(const InsightContext& ctx);
/// analysis = errors | resources.
ToolResult build_error_report(const InsightContext& ctx,
                              const std::string& detailed_mode);

// -- insight_deadcode.cpp -----------------------------------------------------
struct DeadSymbol {
    std::string name;
    std::string path;
    int line;
    std::string type;
    int dynamic{};  // same-name dynamic-dispatch call sites
};

/// The unreferenced code of the analysis scope. Candidates, not verdicts:
/// static reachability sees no reflection, dynamic dispatch or outside caller.
struct DeadCode {
    struct File {
        std::string path;
        int symbols;
    };
    /// A candidate that an agent should mark.
    struct ToAnnotate {
        std::string kind;  // UNUSED TYPE / DEAD EXPORT / ...
        std::string name;
        std::string location;
        std::string reason;  // why static analysis is unsure
    };
    int exported_total = 0;
    std::vector<DeadSymbol> exports;
    std::vector<DeadSymbol> privates;
    std::vector<DeadSymbol> types;
    std::vector<File> files;
    std::vector<ToAnnotate> to_annotate;  // filled for the annotation flow only
};

DeadCode find_dead_code(const InsightContext& ctx, bool flow);

// -- insight_impact.cpp -------------------------------------------------------
ToolResult build_impact_report(const InsightContext& ctx);

// -- insight_security.cpp -----------------------------------------------------
ToolResult build_security_report(const InsightContext& ctx);

}  // namespace insight
}  // namespace mcp
}  // namespace lci
