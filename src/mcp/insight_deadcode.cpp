#include <lci/mcp/insight_modes.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <lci/core/reference_tracker.h>
#include <lci/core/semantic_annotator.h>
#include <lci/git/analyzer.h>
#include <lci/indexing/master_index.h>
#include <lci/language_map.h>
#include <lci/mcp/handlers_analysis.h>
#include <lci/symbol.h>

namespace lci {
namespace mcp {
namespace insight {

DeadCode find_dead_code(const InsightContext& ctx, bool flow) {
    auto& indexer = ctx.indexer;
    SemanticAnnotator* sem_annotator = ctx.sem_annotator;
    const AttributeScope& scope = ctx.scope;
    const std::string& project_root = ctx.project_root;
    DeadCode found;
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
                if (sym == nullptr || !sym->is_exported ||
                    sym->symbol.is_prototype())
                    continue;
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
                ++found.exported_total;
                Disp d = disposition(fid, sym->symbol.line,
                                      sym->symbol.column);
                if (d == Disp::Suppress) continue;
                bool confirmed = d == Disp::Confirmed;
                if (!confirmed && sym->incoming_ref_count > 0) continue;
                if (!confirmed && entry_names.contains(nm)) continue;
                int dyn = same_name.lookup(sym->symbol.name).dynamic;
                found.exports.push_back({sym->symbol.name, rel,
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
                    found.to_annotate.push_back(
                        {"DEAD EXPORT", sym->symbol.name,
                         rel + ":" +
                             std::to_string(sym->symbol.line),
                         std::move(reason)});
                }
            }
        }
    }
    std::sort(found.exports.begin(), found.exports.end(),
              [](const DeadSymbol& a, const DeadSymbol& b) {
                  if (a.path != b.path) return a.path < b.path;
                  return a.line < b.line;
              });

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
                if (sym != nullptr && sym->symbol.is_dispatched())
                    iface_method_names.insert(sym->symbol.name);
            }
        }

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
                    found.privates.push_back(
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
                        found.to_annotate.push_back(
                            {"UNUSED PRIVATE", nm,
                             rel + ":" + std::to_string(ln),
                             std::move(reason)});
                    }
                } else if (type_like) {
                    int dynt = same_name.lookup(nm).dynamic;
                    found.types.push_back(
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
                        found.to_annotate.push_back(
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
                    found.files.push_back({fu.path, fu.symbols});
            }
        }
        auto sort_entries = [](std::vector<DeadSymbol>& v) {
            std::sort(v.begin(), v.end(),
                      [](const DeadSymbol& a, const DeadSymbol& b) {
                          if (a.path != b.path) return a.path < b.path;
                          return a.line < b.line;
                      });
        };
        sort_entries(found.privates);
        sort_entries(found.types);
        std::sort(found.files.begin(), found.files.end(),
                  [](const DeadCode::File& a, const DeadCode::File& b) {
                      if (a.symbols != b.symbols)
                          return a.symbols > b.symbols;
                      return a.path < b.path;
                  });

        if (flow) {
            for (const auto& df : found.files)
                found.to_annotate.push_back(
                    {"UNUSED FILE", df.path, df.path,
                     "no symbol referenced from another file and no "
                     "entry point — a language import mechanism "
                     "(@import/require/extensionless) may not be "
                     "resolved"});
        }
    }
    std::sort(found.to_annotate.begin(), found.to_annotate.end(),
              [](const DeadCode::ToAnnotate& a, const DeadCode::ToAnnotate& b) {
                  if (a.kind != b.kind) return a.kind < b.kind;
                  return a.location < b.location;
              });
    return found;
}

}  // namespace insight
}  // namespace mcp
}  // namespace lci
