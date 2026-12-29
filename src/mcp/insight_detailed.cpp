#include <lci/mcp/insight_modes.h>

#include <algorithm>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include <lci/analysis/clone_detector.h>
#include <lci/analysis/error_handling_analyzer.h>
#include <lci/analysis/side_effect_analyzer.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/semantic_annotator.h>
#include <lci/git/analyzer.h>
#include <lci/indexing/master_index.h>
#include <lci/symbol.h>

namespace lci {
namespace mcp {
namespace insight {

ToolResult build_clones_report(const InsightContext& ctx) {
    const auto& params = ctx.params;
    auto& indexer = ctx.indexer;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    std::ostringstream out;
    // Corpus-wide duplicate code: exact classes over the whole
    // scoped corpus, structural classes among the largest
    // functions (bounded pairwise stage, cap reported below).
    CloneDetector::Options co;
    co.min_lines = params.value("min_lines", co.min_lines);
    co.structural_threshold =
        params.value("threshold", co.structural_threshold);
    co.max_classes = static_cast<int>(ctx.cap(20));
    auto rep = CloneDetector().analyze(indexer, project_root,
                                       scope.allowed, co);
    out << "LCF/1.0\nmode=detailed\nattributes=" << scope.label
        << "\nsub=clones\ntier=2\ntokens=100\n---\n";
    out << "== CLONES ==\n"
        << "functions=" << rep.functions_scanned
        << " classes=" << rep.clone_classes
        << " duplicated_lines=" << rep.duplicated_lines
        << " duplication=" << fmt2(rep.duplication_pct) << "%"
        << " (min_lines=" << co.min_lines << " structural>="
        << fmt2(co.structural_threshold) << ", structural stage "
        << "caps at the " << co.structural_top_n
        << " largest functions)\n";
    for (const auto& cc : rep.classes) {
        out << "  " << (cc.exact ? "exact" : "structural")
            << " x" << cc.members.size() << " lines=" << cc.lines
            << " dup=" << cc.duplicated_lines;
        if (!cc.exact) out << " sim=" << fmt2(cc.similarity);
        out << "\n";
        for (const auto& m : cc.members) {
            out << "    " << m.name << " (" << m.path << ":"
                << m.line << ")\n";
        }
    }
    if (rep.clone_classes >
        static_cast<int>(rep.classes.size())) {
        out << "  ... and "
            << rep.clone_classes -
                   static_cast<int>(rep.classes.size())
            << " smaller classes (raise max_results)\n";
    }
    return ToolResult{finalize_lcf(out), false};
}

ToolResult build_annotate_report(const InsightContext& ctx) {
    const auto& params = ctx.params;
    auto& indexer = ctx.indexer;
    GraphPropagator* propagator = ctx.propagator;
    SemanticAnnotator* sem_annotator = ctx.sem_annotator;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    const auto& files_data = ctx.files();
    std::ostringstream out;
    // The annotation path driver: walk an agent through every @lci:
    // annotation LCI consumes. Each dimension lists the elements that
    // would benefit, why, and the exact marker to add. `target`
    // (all | entry | domain | hotpath | deadcode) filters dimensions.
    std::string tgt = params.value("target", std::string("all"));
    if (tgt != "all" && tgt != "entry" && tgt != "domain" &&
        tgt != "hotpath" && tgt != "deadcode") {
        return make_error_response(
            "code_insight",
            "invalid annotate target '" + tgt +
                "', must be all, entry, domain, hotpath, or deadcode");
    }
    bool want_entry = tgt == "all" || tgt == "entry";
    bool want_domain = tgt == "all" || tgt == "domain";
    bool want_hot = tgt == "all" || tgt == "hotpath";
    bool want_dead = tgt == "all" || tgt == "deadcode";
    int max_results = static_cast<int>(ctx.cap(20));

    // Annotation lookups by the annotator's synthetic (file,line,col)
    // key. Returns the annotation, or nullptr.
    auto annot_at = [&](FileID fid, int line,
                        int column) -> const SemanticAnnotation* {
        if (sem_annotator == nullptr) return nullptr;
        return sem_annotator->get_annotation(
            fid, SemanticAnnotator::annotation_key(fid, line, column));
    };
    auto has_label = [](const SemanticAnnotation* a,
                        std::string_view l) {
        if (a == nullptr) return false;
        for (const auto& x : a->labels)
            if (x == l) return true;
        return a->category == l;
    };

    auto rt_snap = indexer.ref_tracker().pin();

    out << "LCF/1.0\nmode=detailed\nattributes=" << scope.label
        << "\nsub=annotate target=" << tgt
        << "\ntier=2\ntokens=100\n---\n";
    out << "== ANNOTATION PATH ==\n"
        << "how=for each element add the shown @lci: comment above it "
           "in source (or an .lci/annotations/*.json entry for code "
           "you cannot edit), then re-run to see the list shrink. "
           "Each annotation improves a specific analysis.\n";

    // The dimensions below drop what is annotated already before they cut to
    // max_results, so the graph signals they read must not be cut before.
    const ListCap every{std::numeric_limits<size_t>::max()};
    int pending = 0;

    if (want_entry) {
        // Exported callables ranked by transitive reach that carry no
        // entry annotation — the real front doors to confirm so
        // ENTRY POINTS stops being a heuristic guess.
        out << "-- ENTRY (confirm real front doors -> @lci:labels[entry]"
               ", or insight { entry_points \"...\" } in .lci.kdl) --\n";
        // Entry points are call-graph ROOTS: exported callables that
        // nothing in the corpus calls (the external front door), not
        // high-reach utilities. Rank the roots by fan-OUT (how much
        // they drive) so the real front doors lead.
        struct Root { std::string name, loc; int fanout; };
        std::vector<Root> roots;
        for (const auto& f : files_data) {
            std::string rel = git::normalize_rel(f.path, project_root);
            for (const auto* sym : f.symbols) {
                if (sym == nullptr) continue;
                auto t = sym->symbol.type;
                if (t != SymbolType::Function &&
                    t != SymbolType::Method)
                    continue;
                if (!sym->is_exported) continue;
                if (sym->symbol.declaration_only) continue;
                if (sym->symbol.test_scaffold) continue;
                if (sym->incoming_ref_count > 0) continue;  // not a root
                if (has_label(annot_at(sym->symbol.file_id,
                                       sym->symbol.line,
                                       sym->symbol.column),
                              "entry"))
                    continue;
                int fanout =
                    static_cast<int>(sym->outgoing_ref_count);
                roots.push_back(
                    {sym->symbol.name,
                     rel + ":" +
                         std::to_string(sym->symbol.line),
                     fanout});
            }
        }
        std::sort(roots.begin(), roots.end(),
                  [](const Root& a, const Root& b) {
                      if (a.fanout != b.fanout)
                          return a.fanout > b.fanout;
                      return a.name < b.name;
                  });
        int shown = 0;
        for (const auto& r : roots) {
            if (shown >= max_results) break;
            out << "  " << r.name << " (" << r.loc
                << ") fan_out=" << r.fanout
                << "  reason=exported, no in-corpus caller — a "
                   "candidate front door\n";
            ++shown;
            ++pending;
        }
        if (shown == 0)
            out << "  (none pending)\n";
    }

    if (want_domain) {
        // Call-graph communities with no propagated @lci: label — an
        // agent names the domain so CLUSTERS can label it.
        out << "-- DOMAIN (name the communities -> @lci:labels[<concept>]"
               " on an exemplar; propagation spreads it) --\n";
        auto sig = compute_graph_signals(indexer, files_data,
                                         project_root, every.max_results.value(),
                                         propagator, every);
        int shown = 0;
        for (const auto& c : sig.clusters) {
            if (shown >= max_results) break;
            if (c.size < 4) continue;          // dust
            if (!c.domain.empty()) continue;   // already named
            out << "  community size=" << c.size << " exemplars=";
            for (size_t i = 0; i < c.exemplars.size() && i < 3; ++i) {
                if (i) out << ",";
                out << c.exemplars[i];
            }
            out << "  reason=no propagated domain label\n";
            ++shown;
            ++pending;
        }
        if (shown == 0)
            out << "  (none pending)\n";
    }

    if (want_hot) {
        // Memory analysis hints: high-reach functions want a
        // call-frequency; recursion/cycles want a loop bound.
        out << "-- HOTPATH (memory: @lci:call-frequency[hot-path] on "
               "high-reach; @lci:loop-bounded[N] / @lci:loop-weight[w] "
               "on loops & recursion) --\n";
        auto sig = compute_graph_signals(indexer, files_data,
                                         project_root, every.max_results.value(),
                                         propagator, every);
        int shown = 0;
        for (const auto& lb : sig.load_bearing) {
            if (shown >= max_results) break;
            // Skip if it already carries a frequency hint.
            bool annotated = false;
            for (const auto& f : files_data) {
                for (const auto* sym : f.symbols) {
                    if (sym == nullptr || sym->symbol.name != lb.name)
                        continue;
                    const auto* a = annot_at(sym->symbol.file_id,
                                             sym->symbol.line,
                                             sym->symbol.column);
                    if (a && (!a->call_frequency.empty() ||
                              a->has_memory_hints))
                        annotated = true;
                    break;
                }
                if (annotated) break;
            }
            if (annotated) continue;
            out << "  " << lb.name << " (" << lb.location
                << ") reach=" << lb.reach
                << "  suggest=@lci:call-frequency[hot-path]\n";
            ++shown;
            ++pending;
        }
        for (const auto& r : sig.recursion) {
            if (shown >= max_results) break;
            out << "  " << r.first << " (" << r.second
                << ")  reason=recursion, unbounded  "
                   "suggest=@lci:loop-bounded[N]\n";
            ++shown;
            ++pending;
        }
        if (shown == 0)
            out << "  (none pending)\n";
    }

    if (want_dead) {
        // Ambiguous dead-code candidates — the deadcode flow owns the
        // full worklist; here we surface the count + pointer.
        out << "-- DEADCODE (used? -> @lci:exclude[deadcode]; dead? -> "
               "@lci:labels[dead]; full list: analysis=deadcode "
               "flow=true) --\n";
        int dead_candidates = 0;
        for (const auto& f : files_data) {
            for (const auto* sym : f.symbols) {
                if (sym == nullptr) continue;
                auto t = sym->symbol.type;
                bool callable = t == SymbolType::Function ||
                                t == SymbolType::Method;
                if (!callable) continue;
                if (sym->symbol.declaration_only) continue;
                if (sym->symbol.test_scaffold) continue;
                if (sym->is_exported) continue;
                if (sym->incoming_ref_count > 0) continue;
                const auto& nm = sym->symbol.name;
                if (nm == "main" || nm == "init") continue;
                if (nm.starts_with("~") || nm.starts_with("__") ||
                    nm.starts_with("operator"))
                    continue;
                const auto* a = annot_at(sym->symbol.file_id,
                                         sym->symbol.line,
                                         sym->symbol.column);
                bool suppressed = false;
                if (a) {
                    for (const auto& ex : a->excludes)
                        if (ex == "deadcode") suppressed = true;
                }
                if (suppressed) continue;
                ++dead_candidates;
            }
        }
        out << "  pending=" << dead_candidates << "\n";
        pending += dead_candidates;
    }

    out << "total_pending=" << pending << "\n";
    return ToolResult{finalize_lcf(out), false};
}

ToolResult build_deadcode_report(const InsightContext& ctx) {
    const AttributeScope& scope = ctx.scope;
    std::ostringstream out;
    const bool flow = ctx.params.value("flow", false);
    const DeadCode found = find_dead_code(ctx, flow);
    int max_results = static_cast<int>(ctx.cap(30));
    out << "LCF/1.0\nmode=detailed\nattributes=" << scope.label
        << "\nsub=deadcode" << (flow ? " view=annotation_flow" : "")
        << "\ntier=2\ntokens=100\n---\n";
    if (flow) {
        out << "== ANNOTATION FLOW ==\n"
            << "target=deadcode pending=" << found.to_annotate.size()
            << "\n"
            << "how=for each row, decide: if the element IS used "
               "(dynamic dispatch, function value, reflection, public "
               "API), add the @lci: marker shown above it in source "
               "(or an .lci/annotations/*.json entry for code you "
               "cannot edit); if it is truly dead, add "
               "@lci:labels[dead] to confirm it. Re-run to see the "
               "list shrink to verified-dead.\n"
            << "markers: @lci:exclude[deadcode] (used, generic) | "
               "@lci:labels[api] (public surface) | "
               "@lci:labels[dynamic] (dispatched/reflected) | "
               "@lci:labels[entry] (entry point) | "
               "@lci:labels[dead] (confirmed dead)\n";
        size_t fl = std::min(found.to_annotate.size(),
                             static_cast<size_t>(max_results));
        for (size_t i = 0; i < fl; ++i) {
            const auto& it = found.to_annotate[i];
            out << "  " << it.kind << " " << it.name << " ("
                << it.location << ")\n"
                << "    reason=" << it.reason << "\n"
                << "    if-used: @lci:exclude[deadcode]   "
                   "if-dead: @lci:labels[dead]\n";
        }
        if (found.to_annotate.size() > fl)
            out << "  ... and " << found.to_annotate.size() - fl
                << " more (raise max_results)\n";
        if (found.to_annotate.empty())
            out << "(nothing pending — every candidate is either "
                   "annotated or resolved)\n";
        return ToolResult{finalize_lcf(out), false};
    }
    out << "== DEAD EXPORTS ==\n"
        << "exported=" << found.exported_total << " unreferenced="
        << found.exports.size()
        << " (static reachability only — reflection, dynamic "
           "dispatch, and external library consumers are not "
           "visible; methods excluded)\n";
    size_t lim = std::min(found.exports.size(),
                          static_cast<size_t>(max_results));
    for (size_t i = 0; i < lim; ++i) {
        out << "  " << found.exports[i].type << " "
            << found.exports[i].name << " ("
            << found.exports[i].path << ":" << found.exports[i].line << ")";
        if (found.exports[i].dynamic > 0)
            out << " [name dynamically dispatched "
                << found.exports[i].dynamic << "x — may be reached that way]";
        out << "\n";
    }
    if (found.exports.size() > lim) {
        out << "  ... and " << found.exports.size() - lim
            << " more (raise max_results)\n";
    }

    auto emit_list = [&](const char* header,
                         const std::vector<DeadSymbol>& v,
                         const char* caveat) {
        if (v.empty()) return;
        out << header << "\n" << "count=" << v.size();
        if (caveat[0] != '\0') out << " (" << caveat << ")";
        out << "\n";
        size_t l =
            std::min(v.size(), static_cast<size_t>(max_results));
        for (size_t i = 0; i < l; ++i) {
            out << "  " << v[i].type << " " << v[i].name << " ("
                << v[i].path << ":" << v[i].line << ")";
            if (v[i].dynamic > 0)
                out << " [name dynamically dispatched "
                    << v[i].dynamic
                    << "x — may be reached that way]";
            out << "\n";
        }
        if (v.size() > l)
            out << "  ... and " << v.size() - l << " more\n";
    };
    emit_list("== UNUSED PRIVATE ==", found.privates,
              "unexported callables with zero static "
              "references — REVIEW candidates; function-value "
              "and dynamic-dispatch uses are not counted, so "
              "annotate the real ones (see annotation flow)");
    emit_list("== UNUSED TYPES ==", found.types,
              "types with no indexed reference — REVIEW "
              "candidates; template-argument/field/receiver/"
              "namespaced uses may not be counted");
    if (!found.files.empty()) {
        out << "== UNUSED FILES ==\n"
            << "count=" << found.files.size()
            << " (no symbol referenced from any other file and "
               "no entry point; deletion candidates)\n";
        size_t l = std::min(found.files.size(),
                            static_cast<size_t>(max_results));
        for (size_t i = 0; i < l; ++i) {
            out << "  " << found.files[i].path << " ("
                << found.files[i].symbols << " syms)\n";
        }
        if (found.files.size() > l)
            out << "  ... and " << found.files.size() - l
                << " more\n";
    }
    return ToolResult{finalize_lcf(out), false};
}

ToolResult build_error_report(const InsightContext& ctx,
                              const std::string& detailed_mode) {
    auto& indexer = ctx.indexer;
    SideEffectAnalyzer* analyzer = ctx.analyzer;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    std::ostringstream out;
    // Untruncated error-handling / resource finding lists. Fail loud
    // when the side-effect analyzer holds no records (Karpathy #6) —
    // an empty section would read as "no findings".
    // Absent preconditions answer available=false, staying loud
    // (an empty section would read as "no findings") without the
    // error flag (which reads as a code failure to agent callers).
    auto lcf_unavailable = [&](const std::string& reason,
                               const std::string& hint) {
        out << "LCF/1.0\nmode=detailed\nsub=" << detailed_mode
            << "\ntier=2\ntokens=30\n---\n== ANALYSIS ==\n"
            << "available=false\nreason=" << reason << "\nhint="
            << hint << "\n";
        return ToolResult{finalize_lcf(out), false};
    };
    if (!analyzer || analyzer->results().empty()) {
        return lcf_unavailable(
            "analysis=" + detailed_mode +
                " requires side-effect records; the analyzer is "
                "unpopulated for this corpus",
            "index a corpus with functions, or check index_stats");
    }
    if (indexer.config().insight.error_report != "on") {
        return lcf_unavailable(
            "analysis=" + detailed_mode +
                " is BETA and disabled (insight.error_report=" +
                indexer.config().insight.error_report + ")",
            "enable with insight { error_report \"on\" } in "
            ".lci.kdl or LCI_ERROR_REPORT=on");
    }
    auto eh = ErrorHandlingAnalyzer::analyze(*analyzer, indexer,
                                             project_root,
                                             scope.allowed);
    out << "LCF/1.0\nmode=detailed\nattributes=" << scope.label
        << "\nsub=" << detailed_mode
        << "\ntier=2\ntokens=100\n---\n";
    constexpr size_t kAll = static_cast<size_t>(-1);
    if (detailed_mode == "errors") {
        emit_error_handling(out, eh.errors, ctx.cap(kAll), ctx.cap);
    } else {
        emit_resource_management(out, eh.resources, ctx.cap(kAll));
    }
    return ToolResult{finalize_lcf(out), false};
}

}  // namespace insight
}  // namespace mcp
}  // namespace lci
