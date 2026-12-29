#include <lci/mcp/context_manifest_expander.h>

// The expansion directives of ExpansionEngine: what each relationship reaches
// from a hydrated ref. Resolving and hydrating one ref is in
// context_manifest_expander.cpp.

#include <algorithm>
#include <string>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include <lci/analysis/side_effect_analyzer.h>
#include <lci/core/context_lookup.h>
#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>
#include <lci/side_effects.h>

namespace lci {
namespace mcp {

// -- apply_expansions ---------------------------------------------------------

ExpansionEngine::ExpansionResult ExpansionEngine::apply_expansions(
    const ContextRef& ref, HydratedRef& hydrated, FormatType format,
    const std::string& project_root, ExpansionTally& tally) {
    if (ref.expansions.empty()) {
        return {};
    }

    ExpansionResult out;

    for (const auto& directive : ref.expansions) {
        // Refuse an unknown / malformed / depth-exceeding directive visibly
        // rather than skipping it: a caller must learn that a requested
        // relationship was never applied.
        if (auto verr = expansion_directive_error(directive); !verr.empty()) {
            out.errors.push_back({directive, std::move(verr)});
            continue;
        }

        auto [dtype, depth] = parse_expansion_directive(directive);

        // The token budget is owned by the caller's single serialized-JSON
        // accounting; expansions bound only traversal here. Clamp each
        // directive's depth to the shared cap so a cyclic or over-deep graph
        // cannot drive the walk, and report the clamp rather than silently
        // dropping a deeper reach.
        if (depth > tally.max_depth) {
            depth = tally.max_depth;
            tally.traversal_truncated = true;
        }
        tally.relationship = dtype;

        std::vector<HydratedRef> expanded;
        if (dtype == "callers") {
            expanded = expand_callers(ref, depth, project_root, format, tally);
        } else if (dtype == "callees") {
            expanded = expand_callees(ref, depth, project_root, format, tally);
        } else if (dtype == "references") {
            expanded = expand_references(ref, project_root, format, tally);
        } else if (dtype == "dependencies") {
            expanded = expand_dependencies(ref, project_root, format, tally);
        } else if (dtype == "implementations") {
            expanded = expand_implementations(ref, project_root, format, tally);
        } else if (dtype == "interface") {
            expanded = expand_interface(ref, project_root, format, tally);
        } else if (dtype == "siblings") {
            expanded = expand_siblings(ref, project_root, format, tally);
        } else if (dtype == "tests") {
            expanded = expand_tests(ref, project_root, format, tally);
        } else if (dtype == "doc") {
            extract_documentation(ref, hydrated, project_root);
            continue;
        } else if (dtype == "signature") {
            extract_signature_only(hydrated);
            continue;
        } else if (dtype == "side_effects") {
            request_side_effects(hydrated);
            continue;
        } else {
            continue;  // unreachable: expansion_directive_error rejected it
        }

        // Emit the new, already-deduplicated expansion refs; the caller appends
        // them to the working set and the serialized budget decides admission.
        out.expanded.insert(out.expanded.end(),
                            std::make_move_iterator(expanded.begin()),
                            std::make_move_iterator(expanded.end()));
    }

    return out;
}

// -- Expansion helpers --------------------------------------------------------

namespace {

enum class HydrateStep { Emitted, Skipped, CapReached };

// Hydrates one target into `results` unless its identity is already emitted
// (recorded in tally.deduped) or the shared visited cap is spent.
HydrateStep hydrate_one(ExpansionEngine& engine, SymbolID id, std::string label,
                        const std::string& project_root, FormatType format,
                        ExpansionTally& tally,
                        std::vector<HydratedRef>& results) {
    auto result = engine.hydrate_symbol_id(id, format);
    if (!result.error.empty()) return HydrateStep::Skipped;

    std::string key = engine.identity_key(result.ref, project_root);
    if (tally.emitted_keys && tally.emitted_keys->contains(key)) {
        tally.deduped.emplace_back(std::move(key), std::move(label));
        return HydrateStep::Skipped;
    }
    if (tally.visited_used >= tally.visited_cap) {
        tally.traversal_truncated = true;
        return HydrateStep::CapReached;
    }
    ++tally.visited_used;
    if (tally.emitted_keys) tally.emitted_keys->insert(std::move(key));
    if (!label.empty()) result.ref.provenance.push_back(std::move(label));
    results.push_back(std::move(result.ref));
    return HydrateStep::Emitted;
}

/// Hydrate candidate SymbolIDs into NEW, deduplicated expansion refs. Each
/// target is resolved by its exact SymbolID (never re-derived by name), so an
/// expansion sibling cannot be substituted by, or made ambiguous against, a
/// same-name symbol in another file. An identity already present in
/// `tally.emitted_keys` is skipped — its source is never repeated — and recorded
/// in `tally.deduped` with the target's relationship label, so the caller folds
/// the relationship into the surviving entry's provenance. A new identity is
/// labelled with that relationship in its own provenance, inserted into
/// `emitted_keys` and consumes one unit of the shared visited-target budget;
/// once the budget is spent, traversal is marked truncated and no further
/// target is hydrated. This is the single place dedup and traversal bounds are
/// enforced across the whole working set (all primaries and all expansions),
/// rather than per directive.
///
/// `labels` (when non-empty and aligned with `ids`) names each id's explicit
/// relationship, so `dependencies` can carry "dependency:call"/"dependency:
/// import"; an empty entry falls back to the shared `tally.relationship`.
std::vector<HydratedRef> hydrate_symbol_ids(
    ExpansionEngine& engine, const std::vector<SymbolID>& ids,
    const std::vector<std::string>& labels, const std::string& project_root,
    FormatType format, ExpansionTally& tally) {
    std::vector<HydratedRef> results;
    for (size_t i = 0; i < ids.size(); ++i) {
        std::string label = (i < labels.size() && !labels[i].empty())
                                ? labels[i]
                                : tally.relationship;
        if (hydrate_one(engine, ids[i], std::move(label), project_root, format,
                        tally, results) == HydrateStep::CapReached) {
            break;
        }
    }
    return results;
}

// Level-order walk up to `depth` hops from `start`, deduped, so "callers:2"
// reaches callers-of-callers. Each node is hydrated as it is reached, so the
// shared visited cap bounds the WALK: it stops the moment the cap is spent,
// and the last level's neighbours are never fetched. `seen` excludes the
// start symbol, which the caller already emitted as a primary.
template <class Neighbours>
std::vector<HydratedRef> walk_and_hydrate(ExpansionEngine& engine,
                                          SymbolID start, int depth,
                                          Neighbours&& neighbours,
                                          const std::string& project_root,
                                          FormatType format,
                                          ExpansionTally& tally) {
    absl::flat_hash_set<SymbolID> seen;
    seen.insert(start);
    std::vector<HydratedRef> results;
    std::vector<SymbolID> frontier = neighbours(start);
    for (int d = 0; d < depth && !frontier.empty(); ++d) {
        const bool last_level = d + 1 == depth;
        std::vector<SymbolID> next;
        for (auto id : frontier) {
            if (!seen.insert(id).second) continue;
            ++tally.walked;
            if (hydrate_one(engine, id, tally.relationship, project_root,
                            format, tally, results) == HydrateStep::CapReached) {
                return results;
            }
            if (last_level) continue;
            auto more = neighbours(id);
            next.insert(next.end(), more.begin(), more.end());
        }
        frontier = std::move(next);
    }
    return results;
}

// Convenience overload for the single-relationship directives (callers,
// callees, ...) whose label is the shared tally relationship.
std::vector<HydratedRef> hydrate_symbol_ids(
    ExpansionEngine& engine, const std::vector<SymbolID>& ids,
    const std::string& project_root, FormatType format, ExpansionTally& tally) {
    return hydrate_symbol_ids(engine, ids, {}, project_root, format, tally);
}

}  // namespace

std::vector<HydratedRef> ExpansionEngine::expand_callers(
    const ContextRef& ref, int depth, const std::string& project_root,
    FormatType format, ExpansionTally& tally) {
    if (ref.symbol.empty()) return {};

    auto rs = resolve_start(resolve_path(ref.file, project_root), ref.symbol);
    if (rs.status != RefResolution::Resolved) return {};

    auto& tracker = index_.ref_tracker();
    auto rt_snap = tracker.pin();
    auto sym = rt_snap->get_enhanced_symbol(rs.id);
    if (!sym) return {};

    return walk_and_hydrate(
        *this, sym->id, depth,
        [&](SymbolID id) { return tracker.get_caller_symbols(id); },
        project_root, format, tally);
}

std::vector<HydratedRef> ExpansionEngine::expand_callees(
    const ContextRef& ref, int depth, const std::string& project_root,
    FormatType format, ExpansionTally& tally) {
    if (ref.symbol.empty()) return {};

    auto rs = resolve_start(resolve_path(ref.file, project_root), ref.symbol);
    if (rs.status != RefResolution::Resolved) return {};

    auto& tracker = index_.ref_tracker();
    auto rt_snap = tracker.pin();
    auto sym = rt_snap->get_enhanced_symbol(rs.id);
    if (!sym) return {};

    return walk_and_hydrate(
        *this, sym->id, depth,
        [&](SymbolID id) { return tracker.get_callee_symbols(id); },
        project_root, format, tally);
}

std::vector<HydratedRef> ExpansionEngine::expand_references(
    const ContextRef& ref, const std::string& project_root, FormatType /*format*/,
    ExpansionTally& tally) {
    if (ref.symbol.empty()) return {};

    auto rs = resolve_start(resolve_path(ref.file, project_root), ref.symbol);
    if (rs.status != RefResolution::Resolved) return {};

    auto& tracker = index_.ref_tracker();
    auto rt_snap = tracker.pin();
    auto target = rt_snap->get_enhanced_symbol(rs.id);
    if (!target) return {};

    // Incoming reference SITES of the exact selected symbol. Each site is a
    // source location; the enclosing symbol's name and line anchor it.
    auto refs = rt_snap->get_symbol_references(target->id, "incoming");
    std::sort(refs.begin(), refs.end(),
              [](const Reference& a, const Reference& b) {
                  if (a.file_id != b.file_id) return a.file_id < b.file_id;
                  if (a.line != b.line) return a.line < b.line;
                  return a.column < b.column;
              });

    std::vector<HydratedRef> results;
    for (const auto& site : refs) {
        if (site.line <= 0) continue;
        std::string file_path = get_file_path(site.file_id);
        if (file_path.empty()) continue;

        HydratedRef hr;
        hr.file = file_path;
        hr.lines = {site.line, site.line};
        if (auto enclosing = rt_snap->get_enhanced_symbol(site.source_symbol)) {
            hr.symbol = enclosing->symbol.name;
            hr.symbol_type = std::string(to_string(enclosing->symbol.type));
            hr.signature = enclosing->signature;
            hr.is_exported = enclosing->is_exported;
        }
        auto [source, err] =
            extract_source_by_lines(file_path, site.line, site.line);
        if (!err.empty()) continue;
        hr.source = std::move(source);
        // Line numbers are current-index positions, not saved selectors.
        hr.is_line_range_literal = true;
        hr.provenance.push_back("references");
        hr.provenance.push_back(std::string("reference:") +
                                std::string(to_string(site.type)));

        std::string key = identity_key(hr, project_root);
        if (tally.emitted_keys && tally.emitted_keys->contains(key)) {
            // Preserve both the directive and the reference kind on the
            // surviving entry, exactly as a newly-emitted site would carry.
            tally.deduped.emplace_back(key, "references");
            tally.deduped.emplace_back(
                std::move(key),
                std::string("reference:") + std::string(to_string(site.type)));
            continue;
        }
        if (tally.visited_used >= tally.visited_cap) {
            tally.traversal_truncated = true;
            break;
        }
        ++tally.visited_used;
        if (tally.emitted_keys) tally.emitted_keys->insert(std::move(key));
        results.push_back(std::move(hr));
    }
    return results;
}

std::vector<HydratedRef> ExpansionEngine::expand_dependencies(
    const ContextRef& ref, const std::string& project_root, FormatType format,
    ExpansionTally& tally) {
    if (ref.symbol.empty()) return {};

    auto rs = resolve_start(resolve_path(ref.file, project_root), ref.symbol);
    if (rs.status != RefResolution::Resolved) return {};

    auto& tracker = index_.ref_tracker();
    auto rt_snap = tracker.pin();
    auto sym = rt_snap->get_enhanced_symbol(rs.id);
    if (!sym) return {};

    // Direct dependencies only: the selected symbol's resolved outgoing calls
    // and imports, each labelled with its explicit reference type. No graph
    // walk — transitive reach is deliberately out of scope.
    auto refs = rt_snap->get_symbol_references(sym->id, "outgoing");
    std::sort(refs.begin(), refs.end(),
              [](const Reference& a, const Reference& b) {
                  if (a.file_id != b.file_id) return a.file_id < b.file_id;
                  if (a.line != b.line) return a.line < b.line;
                  return a.column < b.column;
              });

    std::vector<SymbolID> ids;
    std::vector<std::string> labels;
    for (const auto& dep : refs) {
        // Only index-backed relationships are dependencies: an unresolved
        // target (an external library) carries no source to hydrate.
        if (dep.target_symbol == 0) continue;
        if (dep.type != ReferenceType::Call && dep.type != ReferenceType::Import) {
            continue;
        }
        ids.push_back(dep.target_symbol);
        labels.push_back(std::string("dependency:") +
                         std::string(to_string(dep.type)));
    }
    return hydrate_symbol_ids(*this, ids, labels, project_root, format, tally);
}

void ExpansionEngine::populate_purity(HydratedRef& hr,
                                      const EnhancedSymbol* sym) {
    hr.purity = {};
    hr.has_purity = false;
    if (sym == nullptr) {
        hr.purity.unavailability_reason = "missing_symbol";
        return;
    }
    if (sym->symbol.type != SymbolType::Function &&
        sym->symbol.type != SymbolType::Method &&
        sym->symbol.type != SymbolType::Constructor) {
        hr.purity.unavailability_reason = "not_a_function";
        return;
    }
    if (analyzer_ == nullptr) {
        hr.purity.unavailability_reason = "analyzer_unavailable";
        return;
    }
    auto info = analyzer_->get_result(
        get_file_path(sym->symbol.file_id), sym->symbol.line,
        sym->symbol.column);
    if (info == nullptr) {
        hr.purity.unavailability_reason = "no_side_effect_record";
        return;
    }
    hr.purity.available = true;
    hr.purity.is_pure = info->is_pure;
    hr.purity.purity_level = std::string(to_string(info->purity_level));
    hr.purity.categories = categories_to_strings(info->categories);
    hr.purity.transitive_categories =
        categories_to_strings(info->transitive_categories);
    hr.purity.purity_score = info->purity_score;
    hr.purity.reasons = info->impurity_reasons;
    hr.purity.unknown_calls = info->unknown_calls;
}

void ExpansionEngine::request_side_effects(HydratedRef& hr) {
    hr.has_purity = true;
    // Symbol refs already carry a populated state (available, or a reason set
    // during hydration). Defensively name a reason for any path that did not
    // reach the analyzer, so an unavailable block is never emitted reason-less.
    if (!hr.purity.available && hr.purity.unavailability_reason.empty()) {
        hr.purity.unavailability_reason =
            hr.symbol.empty() ? "no_symbol" : "no_side_effect_record";
    }
}

std::vector<HydratedRef> ExpansionEngine::expand_implementations(
    const ContextRef& ref, const std::string& project_root, FormatType format,
    ExpansionTally& tally) {
    if (ref.symbol.empty()) return {};

    // Resolve the expansion source by the same identity rule as hydration: a
    // file+symbol binds inside that file only, a same-file overload set is
    // ambiguous (return nothing rather than pick one), and a missing file or
    // symbol is never substituted from elsewhere. The targets below are then
    // hydrated by exact SymbolID, so no same-name sibling leaks in.
    auto rs = resolve_start(resolve_path(ref.file, project_root), ref.symbol);
    if (rs.status != RefResolution::Resolved) return {};

    auto& tracker = index_.ref_tracker();
    auto rt_snap = tracker.pin();
    auto target = rt_snap->get_enhanced_symbol(rs.id);
    if (!target) return {};
    SymbolID target_id = target->id;

    auto impl_ids = tracker.get_implementors(target_id);
    auto derived_ids = tracker.get_derived_types(target_id);

    // Combine
    std::vector<SymbolID> all_ids;
    all_ids.reserve(impl_ids.size() + derived_ids.size());
    all_ids.insert(all_ids.end(), impl_ids.begin(), impl_ids.end());
    all_ids.insert(all_ids.end(), derived_ids.begin(), derived_ids.end());

    return hydrate_symbol_ids(*this, all_ids, project_root, format, tally);
}

std::vector<HydratedRef> ExpansionEngine::expand_interface(
    const ContextRef& ref, const std::string& project_root, FormatType format,
    ExpansionTally& tally) {
    if (ref.symbol.empty()) return {};

    // Same identity rule as hydration (see expand_implementations): resolve the
    // source uniquely inside its file; never pick one of an ambiguous set or
    // substitute a same-name type from another file. Targets hydrate by exact
    // SymbolID.
    auto rs = resolve_start(resolve_path(ref.file, project_root), ref.symbol);
    if (rs.status != RefResolution::Resolved) return {};

    auto& tracker = index_.ref_tracker();
    auto rt_snap = tracker.pin();
    auto target = rt_snap->get_enhanced_symbol(rs.id);
    if (!target) return {};
    SymbolID target_id = target->id;

    auto iface_ids = tracker.get_implemented_interfaces(target_id);
    auto base_ids = tracker.get_base_types(target_id);

    std::vector<SymbolID> all_ids;
    all_ids.reserve(iface_ids.size() + base_ids.size());
    all_ids.insert(all_ids.end(), iface_ids.begin(), iface_ids.end());
    all_ids.insert(all_ids.end(), base_ids.begin(), base_ids.end());

    return hydrate_symbol_ids(*this, all_ids, project_root, format, tally);
}

std::vector<HydratedRef> ExpansionEngine::expand_siblings(
    const ContextRef& ref, const std::string& project_root, FormatType format,
    ExpansionTally& tally) {
    if (ref.symbol.empty()) return {};

    auto rs = resolve_start(resolve_path(ref.file, project_root), ref.symbol);
    if (rs.status != RefResolution::Resolved) return {};

    auto& tracker = index_.ref_tracker();
    auto rt_snap = tracker.pin();
    auto sym = rt_snap->get_enhanced_symbol(rs.id);
    if (!sym) return {};
    if (sym->symbol.type != SymbolType::Method) return {};

    auto file_symbols = rt_snap->get_file_enhanced_symbols(sym->symbol.file_id);
    std::vector<SymbolID> sibling_ids;
    for (const auto& fs : file_symbols) {
        if (fs->id == sym->id) continue;
        if (fs->symbol.type != SymbolType::Method) continue;
        if (!sym->receiver_type.empty() &&
            fs->receiver_type != sym->receiver_type) {
            continue;
        }
        sibling_ids.push_back(fs->id);
    }

    return hydrate_symbol_ids(*this, sibling_ids, project_root, format, tally);
}

std::vector<HydratedRef> ExpansionEngine::expand_tests(
    const ContextRef& ref, const std::string& project_root, FormatType format,
    ExpansionTally& tally) {
    if (ref.symbol.empty()) return {};

    // The symbols in test-attributed files that reference the target — the
    // same definition get_context's test_coverage reads.
    auto rs = resolve_start(resolve_path(ref.file, project_root), ref.symbol);
    if (rs.status != RefResolution::Resolved) return {};
    auto rt_snap = index_.ref_tracker().pin();
    TestReferences tests = find_test_references(*rt_snap, index_, rs.id);
    return hydrate_symbol_ids(*this, tests.symbols, project_root, format,
                              tally);
}

void ExpansionEngine::extract_documentation(const ContextRef& ref,
                                            HydratedRef& hydrated,
                                            const std::string& project_root) {
    // A symbol's documentation is what the parser attached to it, in the
    // language's own form (comment block, docstring). Without any, the source
    // is cleared: the whole body is no documentation.
    if (!ref.symbol.empty()) {
        std::string doc;
        const auto rs =
            resolve_start(resolve_path(ref.file, project_root), ref.symbol);
        if (rs.status == RefResolution::Resolved) {
            auto snap = index_.ref_tracker().pin();
            if (auto sym = snap->get_enhanced_symbol(rs.id)) {
                doc = sym->doc_comment;
            }
        }
        hydrated.source = std::move(doc);
        return;
    }

    // A line range names no symbol: take the comment lines it starts with.
    std::string result;
    size_t pos = 0;
    auto& src = hydrated.source;

    while (pos < src.size()) {
        auto nl = src.find('\n', pos);
        auto line = (nl != std::string::npos) ? src.substr(pos, nl - pos)
                                               : src.substr(pos);
        auto trimmed = line;
        auto first = trimmed.find_first_not_of(" \t");
        if (first != std::string::npos) {
            trimmed = trimmed.substr(first);
        }

        if (trimmed.substr(0, 2) == "//" || trimmed.substr(0, 2) == "/*" ||
            trimmed.substr(0, 1) == "*") {
            if (!result.empty()) result += '\n';
            result += line;
        } else if (!trimmed.empty()) {
            break;
        }

        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    if (!result.empty()) {
        hydrated.source = std::move(result);
    }
}

void ExpansionEngine::extract_signature_only(HydratedRef& ref) {
    size_t pos = 0;
    auto& src = ref.source;

    while (pos < src.size()) {
        auto nl = src.find('\n', pos);
        auto line = (nl != std::string::npos) ? src.substr(pos, nl - pos)
                                               : src.substr(pos);
        auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '/') {
            if (nl == std::string::npos) break;
            pos = nl + 1;
            continue;
        }
        auto trimmed = line.substr(first);
        ref.source = trimmed;
        ref.signature = trimmed;
        return;
    }
}

}  // namespace mcp
}  // namespace lci
