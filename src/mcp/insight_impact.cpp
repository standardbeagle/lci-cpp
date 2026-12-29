#include <lci/mcp/insight_modes.h>

#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <lci/core/reference_tracker.h>
#include <lci/git/analyzer.h>
#include <lci/git/provider.h>
#include <lci/git/request.h>
#include <lci/indexing/master_index.h>
#include <lci/symbol.h>

namespace lci {
namespace mcp {
namespace insight {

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
    git::AnalysisParams ga = git::AnalysisParams::defaults();
    std::string error;
    if (!git::parse_change_scope(params, git::AnalysisScope::WIP, ga, error))
        return make_error_response("code_insight", error);
    git::Provider provider;
    auto lcf_unavail = [&](const std::string& reason,
                           const std::string& hint) {
        out << "LCF/1.0\nmode=detailed\nsub=impact\ntier=2"
            << "\ntokens=30\n---\n== IMPACT ==\n"
            << "available=false\nreason=" << reason
            << "\nhint=" << hint << "\n";
        return ToolResult{finalize_lcf(out), false};
    };
    const git::RepositoryCheck repo =
        git::open_repository(project_root, provider);
    if (!repo.available) {
        return lcf_unavail(repo.reason,
                           repo.nested
                               ? "init a repository at the project root"
                               : "impact reads the change set from git");
    }
    ScopeSet changed;
    if (!provider.get_changed_scope(ga, changed)) {
        return lcf_unavail("git diff failed for scope=" +
                               std::string(to_string(ga.scope)),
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

    int max_results = static_cast<int>(ctx.cap(30));
    out << "LCF/1.0\nmode=detailed\nattributes=" << scope.label
        << "\nsub=impact\ntier=2\ntokens=100\n---\n";
    out << "== IMPACT ==\n"
        << "scope=" << to_string(ga.scope) << " changed_symbols="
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

}  // namespace insight
}  // namespace mcp
}  // namespace lci
