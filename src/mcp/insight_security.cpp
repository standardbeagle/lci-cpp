#include <lci/mcp/insight_modes.h>

#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <lci/core/reference_tracker.h>
#include <lci/git/analyzer.h>
#include <lci/indexing/master_index.h>
#include <lci/symbol.h>

namespace lci {
namespace mcp {
namespace insight {

ToolResult build_security_report(const InsightContext& ctx) {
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

    int max_results = static_cast<int>(ctx.cap(30));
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

}  // namespace insight
}  // namespace mcp
}  // namespace lci
