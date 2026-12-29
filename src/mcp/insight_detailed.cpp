#include <lci/mcp/insight_modes.h>

#include <algorithm>
#include <array>
#include <sstream>
#include <string>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <lci/analysis/clone_detector.h>
#include <lci/analysis/error_handling_analyzer.h>
#include <lci/analysis/side_effect_analyzer.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/semantic_annotator.h>
#include <lci/git/analyzer.h>
#include <lci/git/provider.h>
#include <lci/indexing/master_index.h>
#include <lci/language_map.h>
#include <lci/mcp/handlers_analysis.h>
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
    co.max_classes = params.value("max_results", 20);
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

ToolResult build_impact_report(const InsightContext& ctx) {
    const auto& params = ctx.params;
    auto& indexer = ctx.indexer;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    const auto& files_data = ctx.files();
    std::ostringstream out;
    // Blast radius of changed code (fallow parity): symbols whose
    // spans overlap the change, plus everything that TRANSITIVELY
    // calls them. scope: wip (default, uncommitted working tree),
    // staged, commit, range — same vocabulary as git_analyze.
    git::Provider provider;
    auto lcf_unavail = [&](const std::string& reason,
                           const std::string& hint) {
        out << "LCF/1.0\nmode=detailed\nsub=impact\ntier=2"
            << "\ntokens=30\n---\n== IMPACT ==\n"
            << "available=false\nreason=" << reason
            << "\nhint=" << hint << "\n";
        return ToolResult{finalize_lcf(out), false};
    };
    if (!git::Provider::create(project_root, provider)) {
        return lcf_unavail(
            "not a git repository: " + std::string(project_root),
            "impact reads the change set from git");
    }
    if (provider.repo_root() != project_root &&
        !provider.tracks_any(project_root)) {
        return lcf_unavail(
            "project root is untracked in the enclosing git "
            "repository at " + provider.repo_root(),
            "init a repository at the project root");
    }
    git::AnalysisParams ga = git::AnalysisParams::defaults();
    auto scope_str = params.value("scope", std::string("wip"));
    if (auto parsed = git::parse_analysis_scope(scope_str))
        ga.scope = *parsed;
    else
        return make_error_response(
            "code_insight",
            "invalid impact scope '" + scope_str +
                "', must be wip, staged, commit, or range");
    ga.base_ref = params.value("base_ref", std::string());
    ga.target_ref = params.value("target_ref", std::string());
    ScopeSet changed;
    if (!provider.get_changed_scope(ga, changed)) {
        return lcf_unavail("git diff failed for scope=" + scope_str,
                           "check base_ref/target_ref");
    }

    const auto& ref = indexer.ref_tracker();
    // Seed: symbols overlapping the changed line ranges.
    struct Seed {
        SymbolID id;
        std::string name;
        std::string location;
    };
    std::vector<Seed> seeds;
    absl::flat_hash_map<SymbolID,
                        std::pair<std::string, std::string>>
        sym_meta;  // id -> (name, location)
    // `changed` is keyed repo-relative (git's spelling); locations
    // stay project-relative like every other code_insight path.
    const git::RepoPathMapper to_repo(std::string(project_root),
                                      provider.repo_root());
    for (const auto& f : files_data) {
        std::string rel = git::normalize_rel(f.path, project_root);
        const std::string repo_rel = to_repo.to_repo_rel(f.path);
        for (const auto* sym : f.symbols) {
            if (sym == nullptr) continue;
            auto t = sym->symbol.type;
            if (t != SymbolType::Function &&
                t != SymbolType::Method &&
                t != SymbolType::Constructor)
                continue;
            sym_meta[sym->id] = {
                sym->symbol.name,
                rel + ":" + std::to_string(sym->symbol.line)};
            if (changed.contains_symbol(repo_rel, *sym)) {
                seeds.push_back(
                    {sym->id, sym->symbol.name,
                     rel + ":" +
                         std::to_string(sym->symbol.line)});
            }
        }
    }

    // Reverse BFS: everything that transitively calls a seed.
    absl::flat_hash_map<SymbolID, int> depth;
    std::vector<SymbolID> frontier;
    for (const auto& sd : seeds) {
        if (depth.emplace(sd.id, 0).second)
            frontier.push_back(sd.id);
    }
    for (size_t qi = 0; qi < frontier.size(); ++qi) {
        SymbolID u = frontier[qi];
        int du = depth[u];
        for (SymbolID c : ref.get_caller_symbols(u)) {
            if (depth.emplace(c, du + 1).second)
                frontier.push_back(c);
        }
    }
    absl::flat_hash_set<std::string_view> entry_names;
    entry_names.insert("main");
    for (const auto& ep : indexer.config().insight.entry_points)
        entry_names.insert(ep);
    struct Affected {
        std::string name;
        std::string location;
        int depth;
    };
    std::vector<Affected> affected;
    absl::flat_hash_set<std::string> affected_files;
    int entries_hit = 0;
    for (const auto& [sid, d] : depth) {
        if (d == 0) continue;  // the seeds themselves
        auto mit = sym_meta.find(sid);
        if (mit == sym_meta.end()) continue;
        affected.push_back({mit->second.first, mit->second.second, d});
        auto colon = mit->second.second.rfind(':');
        affected_files.insert(mit->second.second.substr(0, colon));
        if (entry_names.contains(mit->second.first)) ++entries_hit;
    }
    std::sort(affected.begin(), affected.end(),
              [](const Affected& a, const Affected& b) {
                  if (a.depth != b.depth) return a.depth < b.depth;
                  return a.location < b.location;
              });

    int max_results = params.value("max_results", 30);
    out << "LCF/1.0\nmode=detailed\nattributes=" << scope.label
        << "\nsub=impact\ntier=2\ntokens=100\n---\n";
    out << "== IMPACT ==\n"
        << "scope=" << scope_str << " changed_symbols="
        << seeds.size() << " affected_symbols=" << affected.size()
        << " affected_files=" << affected_files.size()
        << " entry_points_affected=" << entries_hit
        << " (transitive callers of the changed symbols; static "
           "call graph — dynamic dispatch is a lower bound; changed "
           "symbols are limited to attributes=" + scope.label +
           ", so test-only edits show changed_symbols=0 unless that "
           "scope includes tests)\n";
    out << "changed:\n";
    size_t sl = std::min(seeds.size(),
                         static_cast<size_t>(max_results));
    for (size_t i = 0; i < sl; ++i)
        out << "  " << seeds[i].name << " (" << seeds[i].location
            << ")\n";
    if (seeds.size() > sl)
        out << "  ... and " << seeds.size() - sl << " more\n";
    if (!affected.empty()) {
        out << "affected (depth = call hops from a change):\n";
        size_t al = std::min(affected.size(),
                             static_cast<size_t>(max_results));
        for (size_t i = 0; i < al; ++i)
            out << "  " << affected[i].name << " ("
                << affected[i].location
                << ") depth=" << affected[i].depth << "\n";
        if (affected.size() > al)
            out << "  ... and " << affected.size() - al
                << " more\n";
    }
    return ToolResult{finalize_lcf(out), false};
}

ToolResult build_security_report(const InsightContext& ctx) {
    const auto& params = ctx.params;
    auto& indexer = ctx.indexer;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    const auto& files_data = ctx.files();
    std::ostringstream out;
    // Dangerous-sink CANDIDATES ranked by reachability from entry
    // points (fallow parity). Name evidence over the raw callee
    // spellings (sinks are usually external and unresolved), ranked
    // by forward BFS distance from mains/config entry points.
    // Candidates, not verdicts: a reachable exec with validated
    // input is fine — the ranking says where to LOOK first.
    struct Sink {
        std::string_view needle;  // matched against callee spelling
        std::string_view category;
        bool prefix;  // prefix match vs exact bare-name match
    };
    static constexpr Sink kSinks[] = {
        {"exec.Command", "process-exec", true},
        {"os.StartProcess", "process-exec", true},
        {"syscall.Exec", "process-exec", true},
        {"child_process", "process-exec", true},
        {"execSync", "process-exec", true},
        {"spawnSync", "process-exec", false},
        {"child_process.spawn", "process-exec", true},
        {"process.spawn", "process-exec", true},
        {"std.process.spawn", "process-exec", true},
        {"std.process.Child", "process-exec", true},
        {"std.process.run", "process-exec", true},
        {"os.StartProcess", "process-exec", true},
        {"popen", "process-exec", true},
        {"proc_open", "process-exec", false},
        {"shell_exec", "process-exec", false},
        {"passthru", "process-exec", false},
        {"os.system", "process-exec", true},
        {"subprocess.run", "process-exec", true},
        {"subprocess.Popen", "process-exec", true},
        {"subprocess.call", "process-exec", true},
        {"os.system", "process-exec", true},
        {"Runtime.getRuntime", "process-exec", true},
        {"ProcessBuilder", "process-exec", false},
        {"eval", "code-eval", false},
        {"exec", "code-eval", false},
        {"unserialize", "deserialization", false},
        {"pickle.loads", "deserialization", true},
        {"pickle.load", "deserialization", true},
        {"Marshal.load", "deserialization", true},
        {"yaml.load", "deserialization", true},
        {"readObject", "deserialization", false},
    };
    auto sink_of = [&](std::string_view callee)
        -> const Sink* {
        std::string_view bare = callee;
        if (auto dot = bare.rfind('.');
            dot != std::string_view::npos)
            bare = bare.substr(dot + 1);
        for (const auto& sk : kSinks) {
            if (sk.prefix) {
                if (callee.size() >= sk.needle.size() &&
                    callee.substr(0, sk.needle.size()) == sk.needle)
                    return &sk;
            } else if (bare == sk.needle) {
                return &sk;
            }
        }
        return nullptr;
    };

    const auto& ref = indexer.ref_tracker();
    auto rt_snap = ref.pin();

    // Entry set + forward BFS depth over resolved call edges.
    absl::flat_hash_set<std::string_view> entry_names;
    entry_names.insert("main");
    for (const auto& ep : indexer.config().insight.entry_points)
        entry_names.insert(ep);
    absl::flat_hash_map<SymbolID, int> depth;
    std::vector<SymbolID> frontier;
    for (const auto& f : files_data) {
        for (const auto* sym : f.symbols) {
            if (sym == nullptr) continue;
            if (entry_names.contains(sym->symbol.name)) {
                depth.emplace(sym->id, 0);
                frontier.push_back(sym->id);
            }
        }
    }
    // Zero entry points in the analysis set (a library, or every main
    // sits in excluded example/test files): reachability is UNDEFINED,
    // not "unreachable" — stamping every sink unreachable is a false
    // negative on risk (pocketbase LaunchURL IS reached from
    // apis/installer.go, but the only main is in an example file).
    const bool have_entries = !frontier.empty();
    for (size_t qi = 0; qi < frontier.size(); ++qi) {
        SymbolID u = frontier[qi];
        int du = depth[u];
        for (SymbolID v : ref.get_callee_symbols(u)) {
            if (depth.emplace(v, du + 1).second)
                frontier.push_back(v);
        }
    }

    struct Candidate {
        std::string category;
        std::string sink;
        std::string symbol;
        std::string location;
        int depth;  // -1 = unreachable from entry points
    };
    std::vector<Candidate> cands;
    for (const auto& f : files_data) {
        std::string rel = git::normalize_rel(f.path, project_root);
        for (const auto* sym : f.symbols) {
            if (sym == nullptr || sym->symbol.test_scaffold) continue;
            auto t = sym->symbol.type;
            if (t != SymbolType::Function && t != SymbolType::Method)
                continue;
            for (const auto& r : rt_snap->get_symbol_references(
                     sym->id, "outgoing")) {
                if (r.type != ReferenceType::Call) continue;
                const Sink* sk = sink_of(r.referenced_name);
                if (sk == nullptr) continue;
                auto dit = depth.find(sym->id);
                cands.push_back(
                    {std::string(sk->category), r.referenced_name,
                     sym->symbol.name,
                     rel + ":" + std::to_string(r.line),
                     dit == depth.end() ? -1 : dit->second});
            }
        }
    }
    std::sort(cands.begin(), cands.end(),
              [&](const Candidate& a, const Candidate& b) {
                  if (have_entries) {
                      bool ra = a.depth >= 0, rb = b.depth >= 0;
                      if (ra != rb) return ra;
                      if (a.depth != b.depth) return a.depth < b.depth;
                  }
                  if (a.location != b.location)
                      return a.location < b.location;
                  return a.sink < b.sink;
              });

    int max_results = params.value("max_results", 30);
    out << "LCF/1.0\nmode=detailed\nattributes=" << scope.label
        << "\nsub=security\ntier=2\ntokens=100\n---\n";
    out << "== SECURITY CANDIDATES ==\n"
        << "count=" << cands.size()
        << " (name-evidence sinks ranked by call-graph distance "
           "from entry points; candidates to review, not "
           "verdicts)\n";
    size_t lim =
        std::min(cands.size(), static_cast<size_t>(max_results));
    for (size_t i = 0; i < lim; ++i) {
        const auto& c = cands[i];
        out << "  " << c.category << " " << c.sink << " in "
            << c.symbol << " (" << c.location << ") ";
        if (c.depth >= 0)
            out << "entry-reachable depth=" << c.depth;
        else if (have_entries)
            out << "unreachable-from-entries";
        else
            out << "reachability-unknown (no entry points in the "
                   "analysis set)";
        out << "\n";
    }
    if (cands.size() > lim)
        out << "  ... and " << cands.size() - lim
            << " more (raise max_results)\n";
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
    int max_results = params.value("max_results", 20);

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
                                         project_root, max_results,
                                         propagator);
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
                                         project_root, max_results,
                                         propagator);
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
    const auto& params = ctx.params;
    auto& indexer = ctx.indexer;
    SemanticAnnotator* sem_annotator = ctx.sem_annotator;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    std::ostringstream out;
    // @lci: annotations curate dead-code: static reachability cannot
    // see dynamic dispatch, function-value registration, reflection,
    // or external library consumers, so ambiguous candidates are
    // resolved by author/agent annotations. Disposition per symbol:
    //   Suppress  -> exclude[deadcode], or a used-label
    //                (api/public/entry/used/keep/dynamic/reflected/
    //                 export), or category api/endpoint/entry.
    //   Confirmed -> label 'dead' (agent has verified it; always
    //                listed, never suppressed).
    enum class Disp { None, Suppress, Confirmed };
    auto disposition = [&](FileID fid, int line, int column) -> Disp {
        if (sem_annotator == nullptr) return Disp::None;
        const auto* a = sem_annotator->get_annotation(
            fid, SemanticAnnotator::annotation_key(fid, line, column));
        if (a == nullptr) return Disp::None;
        for (const auto& l : a->labels) {
            if (l == "dead" || l == "unused") return Disp::Confirmed;
        }
        for (const auto& ex : a->excludes)
            if (ex == "deadcode") return Disp::Suppress;
        static constexpr std::string_view kUsed[] = {
            "api", "public", "entry", "used", "keep",
            "dynamic", "reflected", "export", "exported"};
        for (const auto& l : a->labels)
            for (auto u : kUsed)
                if (l == u) return Disp::Suppress;
        if (a->category == "api" || a->category == "endpoint" ||
            a->category == "entry")
            return Disp::Suppress;
        return Disp::None;
    };
    const bool flow = params.value("flow", false);
    // Flow worklist rows: everything ambiguous an agent should mark.
    struct FlowItem {
        std::string kind;    // UNUSED TYPE / DEAD EXPORT / ...
        std::string name;
        std::string location;
        std::string reason;  // why static analysis is unsure
    };
    std::vector<FlowItem> flow_items;

    // Exported symbols nothing in the corpus references. Static
    // reachability only: reflection, dynamic dispatch, and
    // external consumers of a published library are invisible, so
    // these are removal CANDIDATES, not verdicts. Methods are
    // excluded (interface/trait implementations are called
    // through their interface and would flood this with false
    // positives).
    absl::flat_hash_set<std::string_view> entry_names;
    entry_names.insert("main");
    for (const auto& ep : indexer.config().insight.entry_points) {
        entry_names.insert(ep);
    }
    struct DeadExport {
        std::string name;
        std::string path;
        int line;
        std::string type;
        int dynamic;  // same-name dynamic-dispatch call sites
    };
    std::vector<DeadExport> dead;
    int exported_total = 0;
    {
        auto snap = indexer.load_snapshot();
        auto rt_snap = indexer.ref_tracker().pin();
        // One pass over the snapshot; the per-candidate loop below
        // does O(1) lookups instead of a full ref scan per symbol
        // (O(candidates x refs) before — karpathy #7).
        auto same_name = SameNameCallGrouping::build(*rt_snap);
        auto fids = indexer.get_all_file_ids();
        std::sort(fids.begin(), fids.end());
        // Constructors are invoked through their TYPE, not by a
        // name reference — a function whose name matches any
        // class/struct in the corpus is a constructor pattern and
        // would flood this list (1,327 "dead" exports on the self
        // repo before this filter, ctors/dtors everywhere).
        absl::flat_hash_set<std::string_view> type_names;
        for (auto fid : fids) {
            for (const auto& sym :
                 rt_snap->get_file_enhanced_symbols(fid)) {
                if (sym == nullptr) continue;
                auto t = sym->symbol.type;
                if (t == SymbolType::Class || t == SymbolType::Struct)
                    type_names.insert(sym->symbol.name);
            }
        }
        for (auto fid : fids) {
            auto attr = static_cast<size_t>(snap->attr_of(fid));
            if (attr >= scope.allowed.size() ||
                !scope.allowed[attr])
                continue;
            std::string rel = git::normalize_rel(
                indexer.get_file_path(fid), project_root);
            for (const auto& sym :
                 rt_snap->get_file_enhanced_symbols(fid)) {
                if (sym == nullptr || !sym->is_exported) continue;
                auto t = sym->symbol.type;
                if (t != SymbolType::Function &&
                    t != SymbolType::Class &&
                    t != SymbolType::Struct)
                    continue;
                const auto& nm = sym->symbol.name;
                // Ctors (name == a type), dtors, and operator
                // overloads are reached without name references; a
                // receiver-carrying "function" is an inline class
                // member (C++ header methods extract as Function)
                // and gets the same method exclusion.
                bool class_scoped = false;
                for (const auto& sc : sym->scope_chain) {
                    if (sc.type == ScopeType::Class ||
                        sc.type == ScopeType::Struct) {
                        class_scoped = true;
                        break;
                    }
                }
                if (t == SymbolType::Function &&
                    (nm.starts_with("~") ||
                     nm.starts_with("operator") ||
                     type_names.contains(nm) || class_scoped))
                    continue;
                ++exported_total;
                Disp d = disposition(fid, sym->symbol.line,
                                      sym->symbol.column);
                if (d == Disp::Suppress) continue;
                bool confirmed = d == Disp::Confirmed;
                if (!confirmed && sym->incoming_ref_count > 0) continue;
                if (!confirmed && entry_names.contains(nm)) continue;
                int dyn = same_name.lookup(sym->symbol.name).dynamic;
                dead.push_back({sym->symbol.name, rel,
                                static_cast<int>(sym->symbol.line),
                                std::string(to_string(t)), dyn});
                if (flow && !confirmed) {
                    std::string reason =
                        "exported, zero references — may be a "
                        "public API or dynamically used";
                    if (dyn > 0)
                        reason += "; name dynamically dispatched " +
                                  std::to_string(dyn) +
                                  "x — if reached that way, tag "
                                  "@lci:labels[dynamic]";
                    flow_items.push_back(
                        {"DEAD EXPORT", sym->symbol.name,
                         rel + ":" +
                             std::to_string(sym->symbol.line),
                         std::move(reason)});
                }
            }
        }
    }
    std::sort(dead.begin(), dead.end(),
              [](const DeadExport& a, const DeadExport& b) {
                  if (a.path != b.path) return a.path < b.path;
                  return a.line < b.line;
              });
    int max_results = params.value("max_results", 30);
    out << "LCF/1.0\nmode=detailed\nattributes=" << scope.label
        << "\nsub=deadcode" << (flow ? " view=annotation_flow" : "")
        << "\ntier=2\ntokens=100\n---\n";
    if (!flow)
    out << "== DEAD EXPORTS ==\n"
        << "exported=" << exported_total << " unreferenced="
        << dead.size()
        << " (static reachability only — reflection, dynamic "
           "dispatch, and external library consumers are not "
           "visible; methods excluded)\n";
    size_t lim = std::min(dead.size(),
                          static_cast<size_t>(max_results));
    if (!flow)
    for (size_t i = 0; i < lim; ++i) {
        out << "  " << dead[i].type << " " << dead[i].name << " ("
            << dead[i].path << ":" << dead[i].line << ")";
        if (dead[i].dynamic > 0)
            out << " [name dynamically dispatched "
                << dead[i].dynamic << "x — may be reached that way]";
        out << "\n";
    }
    if (!flow && dead.size() > lim) {
        out << "  ... and " << dead.size() - lim
            << " more (raise max_results)\n";
    }

    // fallow-depth passes over the same snapshot: unused private
    // callables, unused types, unused files. All CANDIDATES under
    // the same static-reachability caveat.
    {
        auto snap = indexer.load_snapshot();
        auto rt_snap = indexer.ref_tracker().pin();
        // One pass over the snapshot; the per-candidate loops below
        // do O(1) lookups instead of a full ref scan per symbol.
        auto same_name = SameNameCallGrouping::build(*rt_snap);
        auto fids = indexer.get_all_file_ids();
        std::sort(fids.begin(), fids.end());

        // Names declared by any interface method spec are dispatched
        // dynamically; a private method with such a name may be an
        // implementation and must not be called dead.
        absl::flat_hash_set<std::string_view> iface_method_names;
        for (auto fid : fids) {
            for (const auto& sym :
                 rt_snap->get_file_enhanced_symbols(fid)) {
                if (sym != nullptr && sym->symbol.declaration_only)
                    iface_method_names.insert(sym->symbol.name);
            }
        }

        struct DeadEntry {
            std::string name;
            std::string path;
            int line;
            std::string type;
            int dynamic{};  // same-name dynamic-dispatch call sites
        };
        std::vector<DeadEntry> dead_private;
        std::vector<DeadEntry> dead_types;
        struct DeadFile {
            std::string path;
            int symbols;
        };
        std::vector<DeadFile> dead_files;
        struct FileUnit {
            std::string path;
            int symbols;
            bool external_use;
            bool entry;
        };
        std::vector<FileUnit> file_units;

        for (auto fid : fids) {
            auto attr = static_cast<size_t>(snap->attr_of(fid));
            if (attr >= scope.allowed.size() || !scope.allowed[attr])
                continue;
            std::string rel = git::normalize_rel(
                indexer.get_file_path(fid), project_root);
            auto syms = rt_snap->get_file_enhanced_symbols(fid);
            int graph_syms = 0;
            bool any_external_use = false;
            bool has_entry = false;
            for (const auto& sym : syms) {
                if (sym == nullptr) continue;
                const auto& nm = sym->symbol.name;
                auto t = sym->symbol.type;
                bool callable = t == SymbolType::Function ||
                                t == SymbolType::Method;
                bool type_like = t == SymbolType::Class ||
                                 t == SymbolType::Struct ||
                                 t == SymbolType::Interface ||
                                 t == SymbolType::Type ||
                                 t == SymbolType::Enum;
                if (!callable && !type_like) continue;
                if (sym->symbol.declaration_only) continue;
                if (sym->symbol.test_scaffold) continue;
                ++graph_syms;
                if (entry_names.contains(nm) || nm == "init")
                    has_entry = true;
                // Cross-file incoming use for the file-level pass.
                if (!any_external_use &&
                    sym->incoming_ref_count > 0) {
                    for (const auto& r : rt_snap->get_symbol_references(
                             sym->id, "incoming")) {
                        if (r.file_id != fid) {
                            any_external_use = true;
                            break;
                        }
                    }
                }
                // A type's declaration line references its own name
                // (type-position ref) — discount self-references
                // before judging it unused.
                int real_incoming = 0;
                if (sym->incoming_ref_count > 0) {
                    if (callable) {
                        real_incoming = sym->incoming_ref_count;
                    } else {
                        for (const auto& r :
                             rt_snap->get_symbol_references(
                                 sym->id, "incoming")) {
                             if (r.source_symbol == sym->id) continue;
                             // Skip the symbol's own name occurrence
                             // on its declaration line.
                             if (r.file_id == fid &&
                                 r.line == sym->symbol.line)
                                 continue;
                            ++real_incoming;
                        }
                    }
                }
                Disp da = disposition(fid, sym->symbol.line,
                                       sym->symbol.column);
                if (da == Disp::Suppress) continue;
                bool confirmed_dead = da == Disp::Confirmed;
                if (!confirmed_dead) {
                    if (real_incoming > 0) continue;
                    if (entry_names.contains(nm) || nm == "init")
                        continue;
                    if (nm.starts_with("~") ||
                        nm.starts_with("__") ||
                        nm.starts_with("operator"))
                        continue;
                }
                int ln = static_cast<int>(sym->symbol.line);
                if (callable && !sym->is_exported) {
                    if (!confirmed_dead &&
                        iface_method_names.contains(nm))
                        continue;
                    int dynp = same_name.lookup(nm).dynamic;
                    dead_private.push_back(
                        {nm, rel, ln, std::string(to_string(t)),
                         dynp});
                    if (flow && !confirmed_dead) {
                        std::string reason =
                            "unexported, zero static references — "
                            "may be a function value, callback, or "
                            "dynamically dispatched";
                        if (dynp > 0)
                            reason += "; name dynamically dispatched " +
                                      std::to_string(dynp) +
                                      "x — if reached that way, tag "
                                      "@lci:labels[dynamic]";
                        flow_items.push_back(
                            {"UNUSED PRIVATE", nm,
                             rel + ":" + std::to_string(ln),
                             std::move(reason)});
                    }
                } else if (type_like) {
                    int dynt = same_name.lookup(nm).dynamic;
                    dead_types.push_back(
                        {nm, rel, ln, std::string(to_string(t)),
                         dynt});
                    if (flow && !confirmed_dead) {
                        std::string reason =
                            "no indexed reference — may be used in "
                            "a template-argument, field, receiver, "
                            "or namespaced position not yet credited";
                        if (dynt > 0)
                            reason += "; name dynamically dispatched " +
                                      std::to_string(dynt) +
                                      "x — if reached that way, tag "
                                      "@lci:labels[dynamic]";
                        flow_items.push_back(
                            {"UNUSED TYPE", nm,
                             rel + ":" + std::to_string(ln),
                             std::move(reason)});
                    }
                }
            }
            // C-family files are excluded from the FILE-level pass:
            // the declaration/implementation split (often several
            // impl files and multi-class headers per unit) divides
            // the use evidence, and stem pairing cannot reassemble
            // it reliably — reference_tracker.cpp read as unused
            // while its header is used everywhere. Symbol-level
            // passes above still cover C++.
            auto fam = language_info_for_path(rel).family;
            if (graph_syms > 0 && fam != LangFamily::kCFamily) {
                file_units.push_back(
                    {rel, graph_syms, any_external_use, has_entry});
            }
        }
        // Header/impl pairing: a C++ impl file's use evidence lives
        // on its header's declarations (reference_tracker.cpp reads
        // as unused while reference_tracker.h is used everywhere).
        // Group by parent-dir-basename + stem and judge the UNIT.
        {
            auto unit_key = [](const std::string& rel) {
                std::string_view v = rel;
                auto dot = v.rfind('.');
                if (dot != std::string_view::npos) v = v.substr(0, dot);
                auto s1 = v.rfind('/');
                if (s1 == std::string_view::npos)
                    return std::string(v);
                auto s2 = v.rfind('/', s1 - 1);
                return std::string(
                    s2 == std::string_view::npos ? v
                                                 : v.substr(s2 + 1));
            };
            absl::flat_hash_map<std::string, std::pair<bool, bool>>
                unit_state;  // key -> (any_use, any_entry)
            for (const auto& fu : file_units) {
                auto& st = unit_state[unit_key(fu.path)];
                st.first |= fu.external_use;
                st.second |= fu.entry;
            }
            for (const auto& fu : file_units) {
                const auto& st = unit_state[unit_key(fu.path)];
                if (!st.first && !st.second)
                    dead_files.push_back({fu.path, fu.symbols});
            }
        }
        auto sort_entries = [](std::vector<DeadEntry>& v) {
            std::sort(v.begin(), v.end(),
                      [](const DeadEntry& a, const DeadEntry& b) {
                          if (a.path != b.path) return a.path < b.path;
                          return a.line < b.line;
                      });
        };
        sort_entries(dead_private);
        sort_entries(dead_types);
        std::sort(dead_files.begin(), dead_files.end(),
                  [](const DeadFile& a, const DeadFile& b) {
                      if (a.symbols != b.symbols)
                          return a.symbols > b.symbols;
                      return a.path < b.path;
                  });

        auto emit_list = [&](const char* header,
                             const std::vector<DeadEntry>& v,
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
        if (!flow)
            emit_list("== UNUSED PRIVATE ==", dead_private,
                      "unexported callables with zero static "
                      "references — REVIEW candidates; function-value "
                      "and dynamic-dispatch uses are not counted, so "
                      "annotate the real ones (see annotation flow)");
        if (!flow)
            emit_list("== UNUSED TYPES ==", dead_types,
                      "types with no indexed reference — REVIEW "
                      "candidates; template-argument/field/receiver/"
                      "namespaced uses may not be counted");
        if (flow) {
            for (const auto& df : dead_files)
                flow_items.push_back(
                    {"UNUSED FILE", df.path, df.path,
                     "no symbol referenced from another file and no "
                     "entry point — a language import mechanism "
                     "(@import/require/extensionless) may not be "
                     "resolved"});
        }
        if (!flow && !dead_files.empty()) {
            out << "== UNUSED FILES ==\n"
                << "count=" << dead_files.size()
                << " (no symbol referenced from any other file and "
                   "no entry point; deletion candidates)\n";
            size_t l = std::min(dead_files.size(),
                                static_cast<size_t>(max_results));
            for (size_t i = 0; i < l; ++i) {
                out << "  " << dead_files[i].path << " ("
                    << dead_files[i].symbols << " syms)\n";
            }
            if (dead_files.size() > l)
                out << "  ... and " << dead_files.size() - l
                    << " more\n";
        }
    }
    if (flow) {
        std::sort(flow_items.begin(), flow_items.end(),
                  [](const FlowItem& a, const FlowItem& b) {
                      if (a.kind != b.kind) return a.kind < b.kind;
                      return a.location < b.location;
                  });
        out << "== ANNOTATION FLOW ==\n"
            << "target=deadcode pending=" << flow_items.size()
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
        size_t fl = std::min(flow_items.size(),
                             static_cast<size_t>(max_results));
        for (size_t i = 0; i < fl; ++i) {
            const auto& it = flow_items[i];
            out << "  " << it.kind << " " << it.name << " ("
                << it.location << ")\n"
                << "    reason=" << it.reason << "\n"
                << "    if-used: @lci:exclude[deadcode]   "
                   "if-dead: @lci:labels[dead]\n";
        }
        if (flow_items.size() > fl)
            out << "  ... and " << flow_items.size() - fl
                << " more (raise max_results)\n";
        if (flow_items.empty())
            out << "(nothing pending — every candidate is either "
                   "annotated or resolved)\n";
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
        emit_error_handling(out, eh.errors, kAll);
    } else {
        emit_resource_management(out, eh.resources, kAll);
    }
    return ToolResult{finalize_lcf(out), false};
}

}  // namespace insight
}  // namespace mcp
}  // namespace lci
