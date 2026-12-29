#include <lci/mcp/handlers_analysis.h>

#include <lci/mcp/handlers_side_effects.h>
#include <lci/mcp/insight_modes.h>

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <lci/analysis/codebase_intelligence.h>
#include <lci/analysis/error_handling_analyzer.h>
#include <lci/analysis/side_effect_analyzer.h>
#include <lci/core/portable.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/validation.h>
#include <lci/version.h>

namespace lci {
namespace mcp {

namespace {
// Upper bound on code_insight max_results. Far past any useful report and
// small enough that no cap site can turn it into an unbounded dump.
constexpr long long kMaxCodeInsightResults = 10000;
}  // namespace

using namespace insight;

// -- handle_code_insight ------------------------------------------------------

ToolResult handle_code_insight(const nlohmann::json& raw_params,
                               CodebaseIntelligenceEngine& engine,
                               MasterIndex& indexer,
                               SideEffectAnalyzer* analyzer,
                               GraphPropagator* propagator,
                               SemanticAnnotator* sem_annotator) {
    auto params = raw_params.is_object() ? raw_params : nlohmann::json::object();
    auto mode = params.value("mode", "overview");

    if (!CodebaseIntelligenceEngine::is_valid_mode(mode)) {
        return make_error_response(
            "code_insight",
            "invalid mode '" + mode + "', must be one of: overview, detailed, "
            "statistics, unified, structure, git_analyze, git_hotspots");
    }

    ListCap cap;
    // Every cap site casts max_results to size_t: -1 became SIZE_MAX (an
    // unlimited dump; clones resized to it) and 0 an empty report that read
    // as "nothing found". Validated once here so no site can see either.
    if (params.contains("max_results")) {
        const auto& v = params["max_results"];
        if (!v.is_number_integer() || v.get<long long>() < 1 ||
            v.get<long long>() > kMaxCodeInsightResults) {
            return make_error_response(
                "code_insight",
                "max_results must be an integer from 1 to " +
                    std::to_string(kMaxCodeInsightResults) + ", got " +
                    v.dump());
        }
        cap.max_results = v.get<size_t>();
    }

    AttributeScope scope;
    std::string scope_error;
    if (!parse_attribute_scope(params, indexer.attr_registry(), scope,
                              scope_error)) {
        return make_error_response("code_insight", scope_error);
    }

    // Corpus data gathered once. file_count drives the structure summary;
    // files_data/symbol_count/project_root feed the engine-backed modes.
    const std::string& project_root = indexer.config().project.root;
    int file_count = indexer.file_count();
    auto corpus = gather_file_symbol_data(indexer, scope);
    auto& files_data = corpus.analyzed;
    int symbol_count = 0;
    for (const auto& f : files_data) {
        symbol_count += static_cast<int>(f.symbols.size());
    }
    // Full indexed path set (includes symbol-less files) — the D4 dir/file
    // census source shared by SUMMARY and the structure builder. file_attrs
    // is parallel to file_paths and carries the index-time PathClassifier
    // attribute (D1) for the structure category buckets.
    std::vector<std::string> file_paths;
    std::vector<PathAttrId> file_attrs;
    {
        auto snap = indexer.load_snapshot();
        for (auto& [path, fid] : indexed_files_by_path(indexer)) {
            file_paths.emplace_back(std::move(path));
            file_attrs.push_back(snap->attr_of(fid));
        }
    }

    InsightContext ctx{params,       engine,     indexer,
                       analyzer,     propagator, sem_annotator,
                       std::move(scope),         project_root,
                       cap,          file_count, symbol_count,
                       std::move(corpus),        std::move(file_paths),
                       std::move(file_attrs)};

    if (mode == "statistics") return build_statistics_report(ctx);
    if (mode == "structure") return build_structure_report(ctx);
    if (mode == "unified") return build_unified_report(ctx);
    if (mode == "git_analyze" || mode == "git_hotspots") {
        return build_git_report(ctx, mode);
    }
    if (mode != "detailed") return build_overview_report(ctx);

    // Detailed sub-mode dispatch. The engine runs the module/layer/
    // feature/vocabulary analyzers and returns the results in the
    // response; the handler renders LCF from those fields (Karpathy #6:
    // don't silently fall through to overview — surface the real data).
    std::string detailed_mode = params.value("analysis",
                                             params.value("detailed_mode", ""));
    if (detailed_mode.empty()) detailed_mode = "modules";
    if (detailed_mode != "modules" && detailed_mode != "layers" &&
        detailed_mode != "features" && detailed_mode != "terms" &&
        detailed_mode != "errors" && detailed_mode != "resources" &&
        detailed_mode != "clones" && detailed_mode != "deadcode" &&
        detailed_mode != "security" && detailed_mode != "impact" &&
        detailed_mode != "annotate") {
        return make_error_response(
            "code_insight",
            "invalid detailed analysis '" + detailed_mode +
            "', must be one of: modules, layers, features, terms, "
            "errors, resources, clones, deadcode, security, impact, "
            "annotate");
    }
    if (detailed_mode == "clones") return build_clones_report(ctx);
    if (detailed_mode == "impact") return build_impact_report(ctx);
    if (detailed_mode == "security") return build_security_report(ctx);
    if (detailed_mode == "annotate") return build_annotate_report(ctx);
    if (detailed_mode == "deadcode") return build_deadcode_report(ctx);
    if (detailed_mode == "errors" || detailed_mode == "resources") {
        return build_error_report(ctx, detailed_mode);
    }
    return build_engine_detailed_report(ctx, detailed_mode);
}


// -- register_analysis_handlers -----------------------------------------------

void register_analysis_handlers(McpServer& server,
                                MasterIndex* indexer,
                                SemanticAnnotator* annotator,
                                SideEffectAnalyzer* analyzer,
                                GraphPropagator* propagator,
                                CodebaseIntelligenceEngine* ci_engine) {
    // Replace "semantic_annotations" stub
    server.add_tool(
        {"semantic_annotations",
         "🏷️  Query symbols by semantic labels or categories. Supports "
         "direct @lci: annotations, external annotation manifests, and "
         "propagated labels through call graphs. See 'info "
         "semantic_annotations'.",
         {{"label", "string", "Semantic label to search for", ""},
          {"category", "string", "Semantic category", ""},
          {"min_strength", "number", "Minimum label strength", ""},
          {"include_direct", "boolean",
           "Include direct annotations", ""},
          {"include_propagated", "boolean",
           "Include propagated labels", ""},
          {"max_results", "integer",
           "Maximum results (keep small to avoid token overload)", ""}},
         {}},
        [annotator, propagator, indexer](const nlohmann::json& p) -> ToolResult {
            if (!annotator) {
                return make_unavailable_response(
                    "semantic_annotations",
                    "semantic annotator not available", "retry shortly; the server is still starting, or this build/config lacks the analyzer");
            }
            return handle_semantic_annotations(p, *annotator, propagator,
                                                indexer);
        }
        // exclusive (default): SemanticAnnotator/GraphPropagator hold their
        // own mutable analysis state; not audited for concurrent reads.
    );

    // Replace "side_effects" stub
    server.add_tool(
        {"side_effects",
         "🔬 Query function purity and side effects. Detects writes to "
         "parameters, globals, closures, I/O operations, and exception "
         "handling. Supports transitive analysis through call graphs. "
         "See 'info side_effects'.",
         {{"mode", "string",
           "Query mode: symbol, file, pure, impure, category, summary", ""},
          {"symbol_id", "string", "Symbol ID for symbol mode", ""},
          {"symbol_name", "string", "Symbol name for symbol mode", ""},
          {"file_path", "string", "File path for file mode", ""},
          {"file_id", "integer", "File ID for file mode", ""},
          {"category", "string",
           "Side effect category: param_write, global_write, io, network, "
           "throw, channel, external_call",
           ""},
          {"include_reasons", "boolean",
           "Include reasons for impurity", ""},
          {"include_transitive", "boolean",
           "Include transitive side effects from callees", ""},
          {"include_confidence", "boolean",
           "Include confidence levels", ""},
          {"max_results", "integer",
           "Maximum results (keep small to avoid token overload)", ""}},
         {}},
        [analyzer, indexer](const nlohmann::json& p) -> ToolResult {
            if (!analyzer) {
                return make_unavailable_response(
                    "side_effects",
                    "side effect analysis not available", "retry shortly; the server is still starting, or this build/config lacks the analyzer");
            }
            return handle_side_effects(p, *analyzer, indexer);
        }
        // exclusive (default): SideEffectAnalyzer state is not audited for
        // concurrent reads.
    );

    // Replace "code_insight" stub
    server.add_tool(
        {"code_insight",
         "🎯 Comprehensive codebase intelligence system for AI agents. "
         "Provides a high-level overview, detailed analysis, code "
         "statistics, and git analysis, more compact than reading source "
         "directly. Modes: overview, detailed, statistics, unified, "
         "structure, git_analyze, git_hotspots. See 'info code_insight'.",
         {{"mode", "string", "Analysis mode", ""},
          {"attributes", "string",
           "Which files to analyze, by file attribute: \"shipping\" (default "
           "— every attribute that activates analysis), \"all\", one "
           "attribute name, or a list (e.g. [\"test\",\"benchmark\"])",
           ""},
          {"analysis", "string",
           "Detailed analysis: modules, layers, features, terms, errors, "
           "resources, clones (corpus-wide duplicate code), deadcode "
           "(unused code; add flow=true for the @lci: annotation worklist), "
           "security (dangerous-sink candidates by entry reach), impact "
           "(blast radius of a git change set), annotate (the @lci: "
           "annotation path driver: what to mark and with which marker)",
           ""},
          {"min_lines", "integer",
           "analysis=clones: minimum normalized body lines for a function "
           "to count (default 6)",
           ""},
          {"threshold", "number",
           "analysis=clones: structural similarity threshold 0-1 "
           "(default 0.9)",
           ""},
          {"target", "string", "analysis=annotate: which annotation dimension (all, entry, domain, hotpath, deadcode)", ""},
          {"flow", "boolean",
           "analysis=deadcode: emit the @lci: annotation worklist (elements "
           "needing a used/dead decision) instead of the candidate lists",
           ""},
          {"max_results", "integer",
           "At most this many rows in every result list (1-10000). Omitted, "
           "each list keeps its own default length (e.g. 12 entry points, 30 "
           "for deadcode, security and impact)",
           ""},
          {"scope", "string",
           "git_analyze: staged (default), wip, commit, range", ""},
          {"base_ref", "string",
           "git_analyze: base ref for commit/range (e.g. HEAD~1, main)", ""},
          {"target_ref", "string",
           "git_analyze: target ref for range (defaults to HEAD)", ""},
          {"time_window", "string",
           "git_hotspots: 7d, 30d (default), 90d, or 1y", ""},
          {"file_pattern", "string", "git_hotspots: glob filter", ""}},
         {},
         {"detailed_mode"}},
        [ci_engine, indexer, analyzer, propagator, annotator](
            const nlohmann::json& p) -> ToolResult {
            if (!ci_engine || !indexer) {
                return make_unavailable_response(
                    "code_insight",
                    "codebase intelligence not available", "retry shortly; the server is still starting, or this build/config lacks the analyzer");
            }
            return handle_code_insight(p, *ci_engine, *indexer, analyzer,
                                       propagator, annotator);
        }
        // exclusive (default): CodebaseIntelligenceEngine builds and caches
        // analysis results — shared mutable state, unaudited for concurrent
        // execution, so the long insight run keeps the exclusive lock.
    );
}

std::string write_error_report_capture(MasterIndex& indexer,
                                       SideEffectAnalyzer* analyzer) {
    if (indexer.config().insight.error_report != "capture") return {};

    namespace fs = std::filesystem;
    // State dir: $XDG_STATE_HOME/lci/error-reports, ~/.local/state fallback.
    fs::path base;
    if (const char* xdg = std::getenv("XDG_STATE_HOME");
        xdg != nullptr && *xdg != '\0') {
        base = fs::path(xdg);
    } else if (const char* home = std::getenv("HOME");
               home != nullptr && *home != '\0') {
        base = fs::path(home) / ".local" / "state";
    } else {
        std::cerr << "error-report capture: no XDG_STATE_HOME or HOME\n";
        return {};
    }
    fs::path dir = base / "lci" / "error-reports";
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        std::cerr << "error-report capture: cannot create " << dir.string()
                  << ": " << ec.message() << "\n";
        return {};
    }

    const std::string& root = indexer.config().project.root;
    std::string slug;
    slug.reserve(root.size());
    for (char c : root) {
        slug += (std::isalnum(static_cast<unsigned char>(c)) || c == '.' ||
                 c == '-')
                    ? c
                    : '-';
    }
    while (!slug.empty() && slug.front() == '-') slug.erase(slug.begin());

    std::ostringstream out;
    out << "LCI ERROR REPORT (beta capture)\n"
        << "root=" << root << "\n"
        << "generated_by=lci " << kVersion << "\n"
        << "mode=capture (insight.error_report) — not published in any tool "
           "response\n---\n";
    if (analyzer == nullptr || analyzer->results().empty()) {
        // Explicit, never silent: an empty capture file that LOOKS like a
        // clean report would be a lie. Name the reason.
        out << "no side-effect records: the AST warmup did not populate the "
               "analyzer (empty, unreadable, or unsupported corpus)\n";
    } else {
        auto eh = ErrorHandlingAnalyzer::analyze(
            *analyzer, indexer, root);
        constexpr size_t kAll = static_cast<size_t>(-1);
        emit_error_handling(out, eh.errors, kAll);
        emit_resource_management(out, eh.resources, kAll);
    }

    fs::path final_path = dir / (slug + ".txt");
    auto err = portable::write_file_atomically(final_path, out.str(), 0644);
    if (!err.empty()) {
        std::cerr << "error-report capture: " << err << "\n";
        return {};
    }
    return final_path.string();
}

}  // namespace mcp
}  // namespace lci
