#include <lci/mcp/insight_modes.h>

#include <algorithm>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <lci/analysis/codebase_intelligence.h>
#include <lci/analysis/coupling_analyzer.h>
#include <lci/analysis/entry_signatures.h>
#include <lci/analysis/error_handling_analyzer.h>
#include <lci/analysis/health_analyzer.h>
#include <lci/analysis/module_analyzer.h>
#include <lci/analysis/naming_analyzer.h>
#include <lci/analysis/side_effect_analyzer.h>
#include <lci/core/reference_tracker.h>
#include <lci/git/analyzer.h>
#include <lci/git/frequency_analyzer.h>
#include <lci/git/provider.h>
#include <lci/indexing/master_index.h>

namespace lci {
namespace mcp {
namespace insight {

// Go-parity: the C++ SideEffectAnalyzer defaults every unanalyzed callable to pure, so
// pure-counting only happens once at least one impure function proves the
// analyzer ran for real (otherwise an unannotated corpus would report
// everything pure, diverging from Go's conservative 0/0).
// `allowed_paths`, when non-null, restricts the tally to those files — the
// analysis scope. Without it purity counted EVERY indexed file (tests,
// examples, docs_src), so its total disagreed with every other section's
// population by up to 8x (fastapi: purity total=4589 vs symbols=562).
PuritySummary tally_purity(
    SideEffectAnalyzer* analyzer,
    const absl::flat_hash_set<std::string_view>* allowed_paths) {
    PuritySummary ps;
    if (!analyzer) return ps;
    auto in_scope = [&](const SideEffectInfo& info) {
        return allowed_paths == nullptr ||
               allowed_paths->contains(std::string_view(info.file_path));
    };
    // One pinned generation for every count below, so pure + impure == total
    // even if a reindex publishes mid-handler.
    const SideEffectResults se_results = analyzer->results();
    int impure_n = 0;
    for (const auto& [key, info] : se_results) {
        (void)key;
        if (in_scope(info) && !info.is_pure) ++impure_n;
    }
    int pure_n = 0;
    if (impure_n > 0) {
        for (const auto& [key, info] : se_results) {
            (void)key;
            if (!in_scope(info) || !info.is_pure) continue;
            ++pure_n;
            if (!info.unknown_calls.empty()) ++ps.pure_with_unknown_calls;
        }
    }
    ps.pure_functions = pure_n;
    ps.impure_functions = impure_n;
    int total_n = 0;
    for (const auto& [key, info] : se_results) {
        (void)key;
        if (in_scope(info)) ++total_n;
    }
    ps.total_functions = total_n;
    ps.purity_ratio = ps.total_functions > 0
        ? static_cast<double>(pure_n) / ps.total_functions
        : 0.0;
    // Effect breakdown (same category bits as side_effect_summary) so the
    // HEALTH purity block can emit the `effects:` line. Counts a function once
    // per category if it (transitively) exhibits it.
    for (const auto& [key, info] : se_results) {
        (void)key;
        if (!in_scope(info)) continue;
        uint32_t combined = info.categories | info.transitive_categories;
        if (combined & side_effect::kParamWrite) ++ps.with_param_writes;
        if (combined & side_effect::kGlobalWrite) ++ps.with_global_writes;
        if (combined & (side_effect::kIO | side_effect::kNetwork |
                        side_effect::kDatabase))
            ++ps.with_io_effects;
        if (combined & side_effect::kThrow) ++ps.with_throws;
    }
    return ps;
}

namespace {

// Shared analysis for the engine-backed modes (overview/unified/
// statistics). The engine's overview pipeline computes the health
// dashboard (complexity, smells, problematic symbols); modules, purity,
// coupling/cohesion and quality are layered on from the dedicated
// analyzers, mirroring Go's Server.buildOverview/Statistics path.
struct EngineData {
    CodebaseIntelligenceEngine::Result result;
    ModuleAnalysis modules;        // directory map -> == REPOSITORY MAP ==
    ModuleAnalysis graph_modules;  // Louvain communities -> == MODULES ==
    PuritySummary purity;
    CouplingAnalyzer::CouplingResult coupling;
    QualityMetrics quality;
    NamingReport naming;
};

EngineData gather_engine(const InsightContext& ctx) {
    const auto& params = ctx.params;
    auto& engine = ctx.engine;
    auto& indexer = ctx.indexer;
    SideEffectAnalyzer* analyzer = ctx.analyzer;
    SemanticAnnotator* sem_annotator = ctx.sem_annotator;
    const std::string& project_root = ctx.project_root;
    const int symbol_count = ctx.symbol_count;
    const auto& files_data = ctx.files();
    CodebaseIntelligenceParams ci;
    ci.mode = "overview";
    ci.include.repository_map = true;
    ci.include.health_dashboard = true;
    ci.include.entry_points = true;
    {
        auto hints = analysis::resolve_entry_hints(
            indexer.config().insight, project_root, sem_annotator);
        ci.entry_point_pins = std::move(hints.pins);
        ci.entry_point_confidence = std::move(hints.confidence);
    }
    if (params.contains("max_results")) {
        ci.max_results = params.value("max_results", 50);
    }
    EngineData d;
    d.result = engine.analyze(ci, files_data,
                              static_cast<int>(files_data.size()),
                              symbol_count);
    d.modules = ModuleAnalyzer().analyze(files_data, project_root);
    {
        const auto& ref = indexer.ref_tracker();
        d.graph_modules = ModuleAnalyzer().analyze_graph(
            files_data, project_root, [&ref](SymbolID id) {
                return ref.get_callee_symbols(id);
            });
    }
    absl::flat_hash_set<std::string_view> scope_paths;
    scope_paths.reserve(files_data.size());
    for (const auto& fd : files_data) scope_paths.insert(fd.path);
    d.purity = tally_purity(analyzer, &scope_paths);
    d.coupling = CouplingAnalyzer().analyze(
        files_data, project_root, [&indexer](SymbolID id) {
            return indexer.ref_tracker().get_outgoing_target_symbols(id);
        });
    // Replace ModuleAnalyzer's placeholder per-module coupling (a 0.30
    // constant inherited from Go) with the real per-package coupling
    // from CouplingAnalyzer. Both key modules by getPackageName, so the
    // names line up. Recompute the aggregate average from real values.
    // == MODULES == now renders graph_modules (real per-community edge
    // metrics); the directory grouping in d.modules feeds only the
    // repository map, which prints no coupling.
    if (d.result.response.health_dashboard) {
        d.quality = HealthAnalyzer::calculate_quality_from_complexity(
            d.result.response.health_dashboard->complexity);
        // Same files-based debt as build_statistics, read straight from
        // the dashboard the engine already computed through its
        // registry-aware HealthAnalyzer — recomputing with a bare
        // HealthAnalyzer() would silently ignore the project's
        // `.lci.kdl` test attributes.
        d.quality.technical_debt_ratio =
            d.result.response.health_dashboard->technical_debt.ratio;
    }
    d.naming = NamingAnalyzer().analyze(
        files_data, indexer.config().synonyms, project_root,
        [&indexer](FileID fid) -> std::string_view {
            return indexer.file_content_store().get_content(fid);
        },
        indexer.config().naming);
    return d;
}

}  // namespace

ToolResult build_overview_report(const InsightContext& ctx) {
    auto& indexer = ctx.indexer;
    SideEffectAnalyzer* analyzer = ctx.analyzer;
    GraphPropagator* propagator = ctx.propagator;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    const int file_count = ctx.file_count;
    const int symbol_count = ctx.symbol_count;
    const auto& files_data = ctx.files();
    const auto& file_paths = ctx.file_paths;
    const auto& corpus = ctx.corpus;
    std::ostringstream out;
    // overview (default) — engine-backed: repository map + health, with
    // the object-IDs workflow hint when smells/problematic symbols are
    // present. Mirrors Go's overview section set (no MODULES/STATISTICS).
    EngineData d = gather_engine(ctx);
    if (!d.result.ok()) {
        return make_error_response("code_insight", d.result.error);
    }
    const auto* hd = d.result.response.health_dashboard.get();
    bool objids = (hd && (!hd->detailed_smells.empty() ||
                          !hd->problematic_symbols.empty())) ||
                  !d.naming.outliers.empty();
    std::optional<ErrorHandlingAnalyzer::Result> eh;
    // BETA gate: the error-handling / resource report ships dark. Only
    // insight { error_report "on" } (or LCI_ERROR_REPORT=on) emits the
    // sections; "capture" generates at server shutdown without
    // publishing here.
    if (indexer.config().insight.error_report == "on" && analyzer &&
        !analyzer->results().empty()) {
        eh = ErrorHandlingAnalyzer::analyze(*analyzer, indexer,
                                            project_root, scope.allowed);
    }
    emit_lcf_header_scoped(out, scope.label, "overview", 1,
                    0);  // placeholder: finalize_lcf rewrites tokens= from the body
    emit_summary(out, files_data, file_paths, project_root, file_count,
                 symbol_count, &corpus.excluded, &indexer.attr_registry(),
                 eh ? &*eh : nullptr);
    emit_repository_map(out, d.modules.modules);
    emit_entry_points(out, d.result.response.entry_points.get(),
                      project_root);
    if (hd) emit_health(out, *hd, &d.purity,
                        analyzer && analyzer->fixpoint_truncated(),
                        SideEffectAnalyzer::kMaxPropagationIterations);
    if (eh) {
        emit_error_handling(out, eh->errors, 5);
        emit_resource_management(out, eh->resources, 5);
    }
    {
        auto sig = compute_graph_signals(indexer, files_data,
                                         project_root, 5, propagator);
        emit_load_bearing(out, sig);
        emit_clusters(out, sig);
        emit_cycles(out, sig.cycles, sig.recursion);
        emit_layer_violations(out, sig.layer_violations);
    }
    emit_vocabulary(out, d.naming);
    if (objids) emit_object_ids_hint(out);
    emit_next_steps(out);
    return ToolResult{finalize_lcf(out), false};
}

ToolResult build_unified_report(const InsightContext& ctx) {
    auto& indexer = ctx.indexer;
    SideEffectAnalyzer* analyzer = ctx.analyzer;
    GraphPropagator* propagator = ctx.propagator;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    const int file_count = ctx.file_count;
    const int symbol_count = ctx.symbol_count;
    const auto& files_data = ctx.files();
    const auto& file_paths = ctx.file_paths;
    const auto& corpus = ctx.corpus;
    std::ostringstream out;
    EngineData d = gather_engine(ctx);
    if (!d.result.ok()) {
        return make_error_response("code_insight", d.result.error);
    }
    const auto* hd = d.result.response.health_dashboard.get();
    bool objids = (hd && (!hd->detailed_smells.empty() ||
                          !hd->problematic_symbols.empty())) ||
                  !d.naming.outliers.empty();
    // Error-handling + resource rollups (after HEALTH, before LOAD
    // BEARING; also feeds the SUMMARY headline). Skipped when the
    // side-effect analyzer holds no records — no stubbed zeros.
    std::optional<ErrorHandlingAnalyzer::Result> eh;
    // BETA gate: the error-handling / resource report ships dark. Only
    // insight { error_report "on" } (or LCI_ERROR_REPORT=on) emits the
    // sections; "capture" generates at server shutdown without
    // publishing here.
    if (indexer.config().insight.error_report == "on" && analyzer &&
        !analyzer->results().empty()) {
        eh = ErrorHandlingAnalyzer::analyze(*analyzer, indexer,
                                            project_root, scope.allowed);
    }
    emit_lcf_header_scoped(out, scope.label, "unified", 1,
                    0);  // placeholder: finalize_lcf rewrites tokens= from the body
    emit_summary(out, files_data, file_paths, project_root, file_count,
                 symbol_count, &corpus.excluded, &indexer.attr_registry(),
                 eh ? &*eh : nullptr);
    emit_repository_map(out, d.modules.modules);
    emit_entry_points(out, d.result.response.entry_points.get(),
                      project_root);
    if (hd) emit_health(out, *hd, &d.purity,
                        analyzer && analyzer->fixpoint_truncated(),
                        SideEffectAnalyzer::kMaxPropagationIterations);
    if (eh) {
        emit_error_handling(out, eh->errors, 5);
        emit_resource_management(out, eh->resources, 5);
    }
    {
        auto sig = compute_graph_signals(indexer, files_data,
                                         project_root, 5, propagator);
        emit_load_bearing(out, sig);
        emit_clusters(out, sig);
        emit_cycles(out, sig.cycles, sig.recursion);
        emit_layer_violations(out, sig.layer_violations);
    }
    emit_modules(out, d.graph_modules);
    emit_dependencies(out, compute_import_dependencies(
                               indexer, files_data, project_root));
    emit_dynamic(out, indexer, files_data, project_root, analyzer);
    if (hd) {
        emit_statistics(out, hd->complexity, d.coupling.coupling,
                        d.coupling.cohesion, d.quality,
                        d.purity.purity_ratio);
    }
    emit_vocabulary(out, d.naming);
    if (objids) emit_object_ids_hint(out);
    emit_next_steps(out);
    return ToolResult{finalize_lcf(out), false};
}

ToolResult build_statistics_report(const InsightContext& ctx) {
    auto& engine = ctx.engine;
    auto& indexer = ctx.indexer;
    SideEffectAnalyzer* analyzer = ctx.analyzer;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    const auto& files_data = ctx.files();
    std::ostringstream out;
    // Data comes from the engine (build_statistics runs the coupling
    // analyzer + derives quality); the handler only renders LCF. purity
    // is sourced from the side-effect analyzer, which the engine does not
    // own, so it is passed in.
    if (files_data.empty()) {
        return make_error_response("code_insight",
                                   "no files provided for analysis");
    }
    CodebaseIntelligenceParams sp;
    sp.mode = "statistics";
    absl::flat_hash_set<std::string_view> scope_paths;
    scope_paths.reserve(files_data.size());
    for (const auto& fd : files_data) scope_paths.insert(fd.path);
    double purity_ratio =
        tally_purity(analyzer, &scope_paths).purity_ratio;
    auto resp = engine.build_statistics(
        sp, files_data, project_root, purity_ratio,
        [&indexer](SymbolID id) {
            return indexer.ref_tracker().get_outgoing_target_symbols(id);
        });
    const auto& sr = *resp.statistics_report;
    emit_lcf_header_scoped(out, scope.label, "statistics", 1,
                    0);  // placeholder: finalize_lcf rewrites tokens= from the body
    emit_statistics(out, sr.complexity, sr.coupling, sr.cohesion,
                    sr.quality, sr.purity_ratio);
    return ToolResult{finalize_lcf(out), false};
}

ToolResult build_structure_report(const InsightContext& ctx) {
    auto& engine = ctx.engine;
    auto& indexer = ctx.indexer;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    const auto& files_data = ctx.files();
    const auto& file_paths = ctx.file_paths;
    const auto& file_attrs = ctx.file_attrs;
    std::ostringstream out;
    // Structure data (dir/type/category breakdown) is computed by the
    // engine from the indexed file paths; the handler only renders LCF.
    // Counts come from the engine's D4 census (dirs = root + every
    // ancestor dir; symbols = ALL symbols with the function subset
    // labeled separately) so they agree with SUMMARY/overview. file_attrs
    // (D1 PathClassifier) drives the tests/docs/example/vendored/
    // generated category buckets.
    CodebaseIntelligenceParams sp;
    sp.mode = "structure";
    auto resp = engine.build_structure(sp, files_data, file_paths,
                                       file_attrs, indexer.attr_registry(),
                                       project_root);
    const auto& s = *resp.structure_analysis;
    out << "LCF/1.0\nmode=structure\ntier=1\ntokens=20\nattributes="
        << scope.label << "\n---\n"
        << "== STRUCTURE ==\n"
        << "dirs=" << s.dir_count << " files=" << s.file_count
        << " symbols=" << s.symbol_count
        << " functions=" << s.function_count
        << " depth=" << s.max_depth << "\n";
    out << "types:";
    for (const auto& [ext, n] : s.types) out << " " << ext << "=" << n;
    out << "\n"
        << "categories: code=" << s.code << " tests=" << s.tests
        << " config=" << s.config << " docs=" << s.docs
        << " other=" << s.other;
    // Attribute-tagged segments print only when present so corpora with
    // no tagged files keep the historical category line.
    if (s.example > 0) out << " example=" << s.example;
    if (s.vendored > 0) out << " vendored=" << s.vendored;
    if (s.generated > 0) out << " generated=" << s.generated;
    out << "\n"
        << "top_dirs:\n";
    size_t shown = std::min(s.top_dirs.size(), size_t{10});
    for (size_t i = 0; i < shown; ++i)
        out << "  " << s.top_dirs[i].first << ": " << s.top_dirs[i].second
            << " files\n";
    out << "---";
    return ToolResult{finalize_lcf(out), false};
}

ToolResult build_git_report(const InsightContext& ctx,
                            const std::string& mode) {
    const auto& params = ctx.params;
    auto& indexer = ctx.indexer;
    const std::string& project_root = ctx.project_root;
    std::ostringstream out;
    // Real git wiring. Go computes these but its LCF formatter discards the
    // git fields (emits an all-zero STATISTICS block); C++ surfaces the
    // real data — intentional enrichment, parity is envelope-only for these
    // two modes (git_hotspots is additionally time-window-volatile). A
    // non-git project root is an absent precondition, not a tool error:
    // answer with an explicit available=false block (isError would read as
    // a code failure to agent callers) — still no fake zeros.
    git::Provider provider;
    if (!git::Provider::create(project_root, provider)) {
        emit_lcf_header(out, mode, 1, 0);  // placeholder: finalize_lcf rewrites tokens= from the body
        out << "== GIT ==\n"
            << "available=false\n"
            << "reason=not a git repository: "
            << (project_root.empty() ? "<no root>" : project_root) << "\n"
            << "hint=git_analyze/git_hotspots need a git checkout; other "
               "modes work\n";
        return ToolResult{finalize_lcf(out), false};
    }
    // Untracked root nested in an outer repo: analyzing would describe
    // THAT repo, not this project (see handle_git_analysis for the same
    // gate). Tracked monorepo subdirs pass.
    if (provider.repo_root() != project_root &&
        !provider.tracks_any(project_root)) {
        emit_lcf_header(out, mode, 1, 0);  // placeholder: finalize_lcf rewrites tokens= from the body
        out << "== GIT ==\n"
            << "available=false\n"
            << "reason=project root is untracked in the enclosing git "
               "repository at "
            << provider.repo_root() << "\n"
            << "hint=init a repository at the project root to analyze it; "
               "other modes work\n";
        return ToolResult{finalize_lcf(out), false};
    }

    if (mode == "git_analyze") {
        git::AnalysisParams ga = git::AnalysisParams::defaults();
        auto scope = params.value("scope", std::string("staged"));
        if (auto parsed = git::parse_analysis_scope(scope))
            ga.scope = *parsed;
        else
            return make_error_response(
                "code_insight",
                "invalid git_analyze scope '" + scope +
                    "', must be staged, wip, commit, or range");
        ga.base_ref = params.value("base_ref", std::string());
        ga.target_ref = params.value("target_ref", std::string());

        git::Analyzer analyzer(provider, indexer);
        git::AnalysisReport report;
        if (!analyzer.analyze(ga, report)) {
            // Name the inputs: the bare message on a missing ref (e.g.
            // HEAD~1 in a shallow single-commit clone) hid the cause
            // entirely.
            std::string detail = "git change analysis failed (scope=" +
                                 scope;
            if (!ga.base_ref.empty())
                detail += " base_ref=" + ga.base_ref;
            if (!ga.target_ref.empty())
                detail += " target_ref=" + ga.target_ref;
            detail += "); check that the refs exist in this clone "
                      "(shallow clones lack parents)";
            return make_error_response("code_insight", detail);
        }
        emit_lcf_header(out, mode, 1, 0);  // placeholder: finalize_lcf rewrites tokens= from the body
        emit_git_changes(out, report, project_root);
    } else {  // git_hotspots
        git::ChangeFrequencyParams fp = git::ChangeFrequencyParams::defaults();
        fp.time_window = params.value("time_window", std::string("30d"));
        fp.file_pattern = params.value("file_pattern", std::string());
        fp.path_scope = git::RepoPathMapper(std::string(project_root),
                                            provider.repo_root())
                            .repo_prefix();
        git::TimeWindow win = git::parse_time_window(fp.time_window);

        git::FrequencyAnalyzer freq(provider);
        git::ChangeFrequencyReport report;
        if (!freq.analyze(fp, report))
            return make_error_response("code_insight",
                                       "git frequency analysis failed");
        emit_lcf_header(out, mode, 1, 0);  // placeholder: finalize_lcf rewrites tokens= from the body
        emit_git_hotspots(out, report, win, project_root);

        // == RISK MATRIX == — churn x complexity, the "refactor here
        // first" join. Both signals existed for years (hotspots here,
        // complexity in HEALTH) but were never combined. Risk is the
        // product of the two normalized ranks; quadrant labels follow
        // the CodeScene convention.
        if (!report.hotspots.empty()) {
            // Keyed repo-relative: hotspot paths come from git log, so a
            // project rooted in a repo subdirectory must re-anchor its
            // index paths under the repo to join at all.
            absl::flat_hash_map<std::string, int> max_cc_by_rel;
            {
                const git::RepoPathMapper to_repo(
                    std::string(project_root), provider.repo_root());
                auto rt_snap = indexer.ref_tracker().pin();
                for (auto fid : indexer.get_all_file_ids()) {
                    std::string rel =
                        to_repo.to_repo_rel(indexer.get_file_path(fid));
                    int max_cc = 0;
                    for (const auto& sym :
                         rt_snap->get_file_enhanced_symbols(fid)) {
                        if (sym && sym->complexity > max_cc)
                            max_cc = sym->complexity;
                    }
                    if (max_cc > 0) max_cc_by_rel[rel] = max_cc;
                }
            }
            struct RiskRow {
                std::string rel;
                int changes;
                int max_cc;
                double risk;
            };
            std::vector<RiskRow> rows;
            int peak_changes = 0, peak_cc = 0;
            for (const auto& h : report.hotspots) {
                auto it = h.metrics.find(win);
                int changes =
                    it != h.metrics.end() ? it->second.change_count : 0;
                if (changes <= 0) continue;
                std::string rel =
                    git::normalize_rel(h.file_path, project_root);
                auto cc_it = max_cc_by_rel.find(rel);
                if (cc_it == max_cc_by_rel.end()) continue;
                rows.push_back({std::move(rel), changes,
                                cc_it->second, 0.0});
                peak_changes = std::max(peak_changes, changes);
                peak_cc = std::max(peak_cc, rows.back().max_cc);
            }
            if (!rows.empty() && peak_changes > 0 && peak_cc > 0) {
                for (auto& r : rows) {
                    r.risk = (static_cast<double>(r.changes) /
                              peak_changes) *
                             (static_cast<double>(r.max_cc) / peak_cc);
                }
                std::sort(rows.begin(), rows.end(),
                          [](const RiskRow& a, const RiskRow& b) {
                              if (a.risk != b.risk)
                                  return a.risk > b.risk;
                              return a.rel < b.rel;
                          });
                out << "== RISK MATRIX ==\n"
                    << "risk = normalized churn x normalized max "
                       "complexity over window=" << to_string(win)
                    << "\n";
                size_t lim = std::min(rows.size(), size_t{10});
                for (size_t i = 0; i < lim; ++i) {
                    const auto& r = rows[i];
                    bool hot = r.changes * 2 >= peak_changes;
                    bool complex_file = r.max_cc * 2 >= peak_cc;
                    const char* quadrant =
                        hot && complex_file ? "refactor-first"
                        : hot               ? "active-simple"
                        : complex_file      ? "latent-complexity"
                                            : "stable";
                    out << "  " << r.rel << " risk=" << fmt2(r.risk)
                        << " changes=" << r.changes
                        << " max_cc=" << r.max_cc << " " << quadrant
                        << "\n";
                }
                out << "---\n";
            }
        }
    }
    return ToolResult{finalize_lcf(out), false};
}

ToolResult build_engine_detailed_report(const InsightContext& ctx,
                                        const std::string& detailed_mode) {
    auto& engine = ctx.engine;
    auto& indexer = ctx.indexer;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    const auto& files_data = ctx.files();
    std::ostringstream out;
    CodebaseIntelligenceParams dp;
    dp.mode = "detailed";
    dp.analysis = detailed_mode;
    const auto& ref = indexer.ref_tracker();
    auto resp = engine.build_detailed(
        dp, files_data, project_root,
        [&ref](SymbolID id) { return ref.get_callee_symbols(id); });

    out << "LCF/1.0\nmode=detailed\nattributes=" << scope.label
        << "\nsub=" << detailed_mode
        << "\ntier=2\ntokens=100\n---\n";
    if (detailed_mode == "modules") {
        const auto& r = *resp.module_analysis;
        const bool graph = r.detection_strategy == "call_graph_louvain";
        out << "== MODULES ==\n"
            << "total=" << r.metrics.total_modules;
        if (graph) out << " modularity=" << fmt2(r.modularity);
        out << " cohesion=" << fmt2(r.metrics.average_cohesion)
            << " coupling="
            << (r.metrics.average_coupling < 0.0
                    ? std::string("n/a")
                    : fmt2(r.metrics.average_coupling))
            << "\n"
            << "strategy=" << r.detection_strategy;
        if (graph)
            out << " (rows = declared modules/dirs; cohesion = share of "
                   "members in the dominant call-graph community)";
        out << "\n";
        size_t shown = std::min(r.modules.size(), size_t{20});
        for (size_t i = 0; i < shown; ++i) {
            const auto& m = r.modules[i];
            out << "  " << m.name << ": type=" << m.type
                << " files=" << m.file_count
                << " funcs=" << m.function_count
                << " cohesion=" << fmt2(m.cohesion_score);
            if (graph) {
                out << " clusters=" << m.community_count
                    << " coupling=" << fmt2(m.coupling_score)
                    << " deps=" << m.external_deps
                    << " instability=" << fmt2(m.stability);
            }
            out << "\n";
        }
        if (r.modules.size() > shown)
            out << "  ... and " << (r.modules.size() - shown) << " more\n";
        if (graph) {
            if (!r.split_dirs.empty()) {
                out << "split (maps to several communities):";
                size_t sl = std::min(r.split_dirs.size(), size_t{8});
                for (size_t i = 0; i < sl; ++i)
                    out << " " << r.split_dirs[i];
                if (r.split_dirs.size() > sl)
                    out << " +" << (r.split_dirs.size() - sl);
                out << "\n";
            }
            size_t ml = std::min(r.misplaced_files.size(), size_t{12});
            if (ml > 0) {
                out << "misplaced (joins another module's community; "
                       "shared/utility communities exempt):\n";
                for (size_t i = 0; i < ml; ++i) {
                    const auto& f = r.misplaced_files[i];
                    out << "  " << f.file;
                    if (f.kind == "entangled") {
                        out << " entangled with " << f.belongs_with
                            << " (untangle in place)";
                    } else if (f.kind == "extension") {
                        out << " extends " << f.belongs_with
                            << " (cross-package extension point)";
                    } else {
                        out << " -> belongs with " << f.belongs_with;
                    }
                    out << " (" << f.symbols << "/" << f.total_symbols
                        << " syms)\n";
                }
                if (r.misplaced_files.size() > ml)
                    out << "  ... and " << (r.misplaced_files.size() - ml)
                        << " more\n";
            }
            size_t cl = std::min(r.communities.size(), size_t{12});
            if (cl > 0) {
                out << "actual (call-graph communities; refactoring "
                       "guide):\n";
                for (size_t i = 0; i < cl; ++i) {
                    const auto& c = r.communities[i];
                    out << "  " << c.label << ": syms=" << c.size
                        << " files=" << c.files;
                    if (c.dirs.size() > 1) {
                        out << " dirs=";
                        size_t dl = std::min(c.dirs.size(), size_t{3});
                        for (size_t d = 0; d < dl; ++d) {
                            if (d) out << ",";
                            out << c.dirs[d];
                        }
                        if (c.dirs.size() > dl)
                            out << ",+" << (c.dirs.size() - dl);
                    }
                    out << "\n";
                }
                if (r.communities.size() > cl)
                    out << "  ... and " << (r.communities.size() - cl)
                        << " more communities\n";
            }
            size_t tl = std::min(r.tight_couplings.size(), size_t{12});
            if (tl > 0) {
                out << "tight coupling (calls many internals; consider "
                       "an interface):\n";
                for (size_t i = 0; i < tl; ++i) {
                    const auto& t = r.tight_couplings[i];
                    out << "  " << t.caller << " -> " << t.callee
                        << " targets>=" << t.distinct_targets
                        << " edges=" << t.edges << "\n";
                }
                if (r.tight_couplings.size() > tl)
                    out << "  ... and "
                        << (r.tight_couplings.size() - tl) << " more\n";
            }
        }
    } else if (detailed_mode == "layers") {
        const auto& r = *resp.layer_analysis;
        out << "== LAYERS ==\n"
            << "total=" << r.layers.size() << "\n";
        for (const auto& l : r.layers) {
            out << "  " << l.name << ": depth=" << l.depth
                << " modules=" << l.modules.size()
                << " symbols=" << l.metrics.symbol_count
                << " cohesion=" << fmt2(l.metrics.cohesion_score) << "\n";
        }
        for (const auto& p : r.patterns) {
            out << "  pattern: " << p.name
                << " confidence=" << fmt2(p.confidence) << "\n";
        }
        out << "  next: call-edge layer violations are in "
               "code_insight {\"mode\":\"overview\"} == LAYER "
               "VIOLATIONS ==\n";
    } else if (detailed_mode == "features") {
        const auto& r = *resp.feature_analysis;
        out << "== FEATURES ==\n"
            << "total=" << r.metrics.total_features
            << " avg_components=" << fmt2(r.metrics.average_components)
            << " avg_cohesion=" << fmt2(r.metrics.avg_cohesion)
            << " avg_complexity=" << fmt2(r.metrics.avg_complexity) << "\n";
        size_t shown = std::min(r.features.size(), size_t{20});
        for (size_t i = 0; i < shown; ++i) {
            const auto& f = r.features[i];
            out << "  " << f.name
                << ": module=" << f.primary_module
                << " components=" << f.components.size()
                << " confidence=" << fmt2(f.confidence) << "\n";
        }
        if (r.features.size() > shown)
            out << "  ... and " << (r.features.size() - shown) << " more\n";
        for (const auto& d : r.cross_feature_deps) {
            out << "  dep: " << d.feature_a << "->" << d.feature_b
                << " type=" << d.type
                << " strength=" << fmt2(d.strength) << "\n";
        }
    } else {  // terms
        const auto& terms = resp.domain_terms;
        out << "== TERMS ==\n"
            << "total=" << terms.size() << "\n";
        size_t shown = std::min(terms.size(), size_t{30});
        for (size_t i = 0; i < shown; ++i) {
            const auto& t = terms[i];
            out << "  " << t.domain
                << ": count=" << t.count
                << " confidence=" << fmt2(t.confidence)
                << " terms=" << t.terms.size() << "\n";
        }
        if (terms.size() > shown)
            out << "  ... and " << (terms.size() - shown) << " more\n";
    }
    out << "---";
    return ToolResult{finalize_lcf(out), false};
}

}  // namespace insight
}  // namespace mcp
}  // namespace lci
