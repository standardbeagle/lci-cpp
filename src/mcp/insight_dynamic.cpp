// == DYNAMIC == and the evidence rule behind it, which analysis=deadcode reads
// too (SameNameCallGrouping).
#include <lci/mcp/handlers_analysis.h>
#include <lci/mcp/insight_sections.h>

#include <algorithm>
#include <string>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include <lci/analysis/side_effect_analyzer.h>
#include <lci/core/reference_tracker.h>
#include <lci/git/analyzer.h>
#include <lci/indexing/master_index.h>
#include <lci/symbol.h>

namespace lci {
namespace mcp {

namespace {

/// Tail of a call-site spelling: the text after the last '.'/':' qualifier.
/// Mirrors classify_same_name_calls' matching rule for bare-name queries.
std::string_view call_tail(std::string_view spelling) {
    auto dot = spelling.rfind('.');
    auto colon = spelling.rfind(':');
    size_t cut = std::string_view::npos;
    if (dot != std::string_view::npos) cut = dot;
    if (colon != std::string_view::npos && (cut == std::string_view::npos ||
                                            colon > cut))
        cut = colon;
    return cut == std::string_view::npos ? spelling : spelling.substr(cut + 1);
}

/// Names carrying at least one bodiless DECLARATION (an interface / abstract /
/// trait method spec). A call landing on such a symbol — or an unresolved call
/// of that name through an unknown-typed receiver — is genuine runtime
/// dispatch. This is the only positive dynamic-dispatch evidence a reference
/// snapshot holds: `foreign_receiver` alone only says the receiver's static
/// type is unknown, which is equally true of every stdlib member call
/// (vector::size, set::empty) that the index simply cannot see (ANA-8).
using DeclNames = absl::flat_hash_set<std::string>;

DeclNames collect_declaration_names(const ReferenceTracker::Snapshot& snap) {
    DeclNames names;
    snap.symbols.range([&](SymbolID, const EnhancedSymbol& sym) {
        if (!sym.symbol.declaration_only) return true;
        switch (sym.symbol.type) {
            case SymbolType::Function:
            case SymbolType::Method:
            case SymbolType::Constructor:
                names.insert(sym.symbol.name);
                break;
            default:
                break;
        }
        return true;
    });
    return names;
}

/// True when a live Call ref is genuine dynamic dispatch (evidence-based,
/// ANA-8). `decl_names` is the precomputed declaration-name set.
bool is_dynamic_call(const ReferenceTracker::Snapshot& snap, const StoredRef& r,
                     const DeclNames& decl_names) {
    if (r.target_symbol != 0) {
        const auto* tsym = snap.symbols.get(r.target_symbol);
        return tsym != nullptr && tsym->symbol.declaration_only;
    }
    return r.foreign_receiver &&
           decl_names.contains(call_tail(snap.ref_names[r.name_id]));
}

/// Corpus-wide Call resolution split using the evidence rule above. Replaces
/// Snapshot::call_resolution_totals, which counted every foreign-receiver call
/// as dynamic (ANA-8).
struct EvidenceCallTotals {
    int resolved{};
    int dynamic{};
    int unresolved{};
};

EvidenceCallTotals evidence_call_totals(
    const ReferenceTracker::Snapshot& snap, const DeclNames& decl_names) {
    EvidenceCallTotals t;
    for (const auto& [fid, vec] : snap.refs_by_file) {
        for (const auto& r : vec) {
            if (r.dead || r.type != ReferenceType::Call) continue;
            if (r.target_symbol != 0) {
                const auto* tsym = snap.symbols.get(r.target_symbol);
                if (tsym != nullptr && tsym->symbol.declaration_only)
                    ++t.dynamic;
                else
                    ++t.resolved;
            } else if (is_dynamic_call(snap, r, decl_names)) {
                ++t.dynamic;
            } else {
                ++t.unresolved;
            }
        }
    }
    return t;
}

/// Dynamic calls MADE BY `symbol_id` under the evidence rule. Replaces
/// Snapshot::count_dynamic_calls_out (ANA-8).
int evidence_dynamic_calls_out(const ReferenceTracker::Snapshot& snap,
                               SymbolID symbol_id,
                               const DeclNames& decl_names) {
    auto it = snap.outgoing_refs.find(symbol_id);
    if (it == snap.outgoing_refs.end()) return 0;
    int n = 0;
    for (uint64_t rid : it->second) {
        const StoredRef* r = snap.find_ref(rid);
        if (r == nullptr || r->type != ReferenceType::Call) continue;
        if (is_dynamic_call(snap, *r, decl_names)) ++n;
    }
    return n;
}

}  // namespace

SameNameCallGrouping SameNameCallGrouping::build(
    const ReferenceTracker::Snapshot& snap) {
    SameNameCallGrouping g;
    g.by_tail_.reserve(snap.ref_names.size());
    const DeclNames decl_names = collect_declaration_names(snap);
    for (const auto& [fid, vec] : snap.refs_by_file) {
        for (const auto& r : vec) {
            if (r.dead || r.type != ReferenceType::Call) continue;
            // DYNAMIC requires evidence (ANA-8): a call pinned to a bodiless
            // declaration (the impl chosen at runtime), or an unresolved call
            // whose name matches such a declaration (an interface method
            // reached through an untyped receiver). A foreign-receiver call
            // with no declaration behind its name is UNRESOLVED — the receiver
            // type is unknown, not provably dynamic. Resolved-to-body calls
            // are not counted.
            std::string_view tail =
                call_tail(snap.ref_names[r.name_id]);
            int Stats::* bucket;
            if (r.target_symbol != 0) {
                const auto* tsym = snap.symbols.get(r.target_symbol);
                if (tsym == nullptr || !tsym->symbol.declaration_only) {
                    continue;
                }
                bucket = &Stats::dynamic;
            } else if (is_dynamic_call(snap, r, decl_names)) {
                bucket = &Stats::dynamic;
            } else {
                bucket = &Stats::unresolved;
            }
            auto it = g.by_tail_.find(tail);
            if (it == g.by_tail_.end()) {
                it = g.by_tail_.emplace(tail, Stats{}).first;
            }
            ++(it->second.*bucket);
        }
    }
    return g;
}

namespace insight {

// == DYNAMIC == : where the code opts OUT of static analysis.
// Dynamic dispatch (calls through an unknown-typed receiver) and
// reflection are invisible to the call graph, so this maps how much
// control flow is hidden, the hubs that dispatch dynamically, and
// symbols reachable only through a dynamic call (they look dead but
// are not). Using these features is an explicit, local decision — the
// map tells a reader which seams need runtime reasoning/tests.
void emit_dynamic(std::ostringstream& out, MasterIndex& indexer,
                  const std::vector<FileSymbolData>& files_data,
                  const std::string& project_root,
                  SideEffectAnalyzer* analyzer, ListCap cap) {
    auto rt_snap = indexer.ref_tracker().pin();
    const DeclNames decl_names = collect_declaration_names(*rt_snap);
    auto totals = evidence_call_totals(*rt_snap, decl_names);
    int all_calls =
        totals.resolved + totals.dynamic + totals.unresolved;
    if (totals.dynamic > 0) {
        double pct = all_calls > 0
                         ? 100.0 * totals.dynamic /
                               static_cast<double>(all_calls)
                         : 0.0;
        out << "== DYNAMIC ==\n"
            << "dynamic_call_sites=" << totals.dynamic << " of "
            << all_calls << " calls (" << fmt2(pct)
            << "% dispatch through an interface/virtual target or "
               "reflection — invisible to the static call graph; "
            << totals.unresolved
            << " other calls are unresolved member/free calls, not "
               "dynamic dispatch)\n";

        // Hubs: functions making the most dynamic calls (the framework
        // / plugin / registry seams).
        struct Hub {
            std::string name;
            std::string loc;
            int dyn;
        };
        std::vector<Hub> hubs;
        // Reached-only-dynamically: callable, zero static callers, but
        // named by >=1 dynamic call site.
        struct DynOnly {
            std::string name;
            std::string loc;
            int dyn;
        };
        std::vector<DynOnly> dyn_only;
        // One pass over the snapshot, then O(1) per candidate —
        // classify_same_name_calls per symbol is O(symbols x refs).
        auto same_name = SameNameCallGrouping::build(*rt_snap);
        for (const auto& f : files_data) {
            std::string rel = git::normalize_rel(f.path, project_root);
            for (const auto* sym : f.symbols) {
                if (sym == nullptr || sym->symbol.test_scaffold)
                    continue;
                auto t = sym->symbol.type;
                bool callable = t == SymbolType::Function ||
                                t == SymbolType::Method ||
                                t == SymbolType::Constructor;
                if (!callable) continue;
                std::string loc =
                    rel + ":" + std::to_string(sym->symbol.line);
                int dout =
                    evidence_dynamic_calls_out(*rt_snap, sym->id,
                                               decl_names);
                if (dout > 0) hubs.push_back({sym->symbol.name, loc, dout});
                if (sym->incoming_ref_count == 0 &&
                    !sym->symbol.declaration_only) {
                    auto st = same_name.lookup(sym->symbol.name);
                    if (st.dynamic > 0)
                        dyn_only.push_back(
                            {sym->symbol.name, loc, st.dynamic});
                }
            }
        }
        std::sort(hubs.begin(), hubs.end(),
                  [](const Hub& a, const Hub& b) {
                      if (a.dyn != b.dyn) return a.dyn > b.dyn;
                      return a.loc < b.loc;
                  });
        std::sort(dyn_only.begin(), dyn_only.end(),
                  [](const DynOnly& a, const DynOnly& b) {
                      if (a.dyn != b.dyn) return a.dyn > b.dyn;
                      return a.loc < b.loc;
                  });
        if (!hubs.empty()) {
            out << "dynamic hubs (dispatch the most; framework/plugin "
                   "seams):\n";
            for (size_t i = 0; i < hubs.size() && i < cap(5); ++i)
                out << "  " << hubs[i].name << " (" << hubs[i].loc
                    << ") dynamic_calls=" << hubs[i].dyn << "\n";
        }
        if (!dyn_only.empty()) {
            out << "reached only dynamically (0 static callers; look "
                   "dead but are dispatched to):\n";
            for (size_t i = 0; i < dyn_only.size() && i < cap(5); ++i)
                out << "  " << dyn_only[i].name << " ("
                    << dyn_only[i].loc
                    << ") dynamic_callers=" << dyn_only[i].dyn << "\n";
        }
        // Reflection / eval escapes: the true "can jump anywhere"
        // points, from the side-effect classifier.
        if (analyzer != nullptr) {
            // One pinned generation for the whole scan: consistent
            // across a concurrent publish, and no per-symbol refcount.
            const SideEffectResults se_results = analyzer->results();
            std::vector<std::string> escapes;
            for (const auto& f : files_data) {
                std::string rel =
                    git::normalize_rel(f.path, project_root);
                for (const auto* sym : f.symbols) {
                    if (sym == nullptr || sym->symbol.name.empty())
                        continue;
                    auto t2 = sym->symbol.type;
                    if (t2 != SymbolType::Function &&
                        t2 != SymbolType::Method &&
                        t2 != SymbolType::Constructor)
                        continue;
                    const auto* se = se_results.find(
                        f.path, sym->symbol.line, sym->symbol.column);
                    if (se == nullptr) continue;
                    if (se->categories & side_effect::kDynamicCall)
                        escapes.push_back(
                            sym->symbol.name + " (" + rel + ":" +
                            std::to_string(sym->symbol.line) + ")");
                }
            }
            std::sort(escapes.begin(), escapes.end());
            if (!escapes.empty()) {
                out << "reflection/eval escapes (dispatch to anything "
                       "at runtime):\n";
                for (size_t i = 0; i < escapes.size() && i < cap(5); ++i)
                    out << "  " << escapes[i] << "\n";
            }
        }
        out << "---\n";
    }
}

}  // namespace insight
}  // namespace mcp
}  // namespace lci
