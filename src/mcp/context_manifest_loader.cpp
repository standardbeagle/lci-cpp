#include <lci/mcp/context_manifest_loader.h>

#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <lci/indexing/master_index.h>
#include <lci/mcp/context_manifest_expander.h>
#include <lci/mcp/context_manifest_json.h>

namespace lci {
namespace mcp {

ToolResult hydrate_manifest(const ContextManifest& manifest,
                            std::vector<UnresolvedRef> invalid_refs,
                            FormatType format, int max_tokens,
                            MasterIndex& indexer,
                            const std::string& project_root,
                            const SideEffectAnalyzer* analyzer) {
    const auto& refs = manifest.refs;
    const bool bounded = max_tokens > 0;
    const size_t byte_ceiling = bounded
        ? static_cast<size_t>(max_tokens) * 4
        : std::numeric_limits<size_t>::max();

    // Traversal input bound, applied to a bounded load only: a request naming
    // more refs than the documented cap is rejected as a typed error rather
    // than silently traversed. An unlimited load preserves legacy behavior.
    if (bounded &&
        refs.size() > static_cast<size_t>(kHydrationMaxInputRefs)) {
        nlohmann::json err;
        err["success"] = false;
        err["operation"] = "context";
        err["code"] = "too_many_refs";
        err["error"] = "a bounded load accepts at most " +
                       std::to_string(kHydrationMaxInputRefs) +
                       " input refs (got " +
                       std::to_string(refs.size()) +
                       "); set max_tokens to 0 for an unbounded load";
        return {dump_json_lossy(err), true};
    }

    // Parse-time invalid selectors surface as unresolved entries (preserving
    // their original selectors/roles) alongside any that fail hydration.
    std::vector<UnresolvedRef> unresolved = std::move(invalid_refs);

    ExpansionEngine engine(indexer);
    engine.set_side_effect_analyzer(analyzer);

    // Ordered working-set candidates. Identities are deduplicated across the
    // WHOLE set (primaries first, then every expansion target) BEFORE any
    // budget decision, so an identity's source is hydrated once and the budget
    // only chooses how much of that deduplicated set to admit. `is_expansion`
    // lets the emitted stats report primaries-omitted and expansions-omitted
    // separately.
    struct Candidate {
        HydratedRef hr;
        bool is_expansion{};
        size_t obj_bytes{};  // serialized bytes of just this ref object
    };
    std::vector<Candidate> candidates;
    candidates.reserve(refs.size());
    absl::flat_hash_set<std::string> emitted_keys;
    absl::flat_hash_map<std::string, size_t> key_to_index;
    std::vector<int> ref_to_candidate(refs.size(), -1);

    auto add_provenance = [](HydratedRef& hr, const std::string& label) {
        if (label.empty()) return;
        for (const auto& p : hr.provenance) {
            if (p == label) return;
        }
        hr.provenance.push_back(label);
    };

    // Register a hydrated ref under its canonical identity: a first sighting
    // becomes a candidate; a repeat merges its role/relationship into the
    // surviving entry's provenance without adding another source. Returns the
    // candidate index (new or existing).
    auto register_identity = [&](HydratedRef hr, bool is_expansion,
                                 const std::string& label) -> size_t {
        std::string key = engine.identity_key(hr, project_root);
        auto it = key_to_index.find(key);
        if (it != key_to_index.end()) {
            HydratedRef& kept = candidates[it->second].hr;
            add_provenance(kept, label);
            // Saved twice: it is unchanged only since both.
            kept.changed = kept.changed || hr.changed;
            return it->second;
        }
        size_t idx = candidates.size();
        add_provenance(hr, label);
        key_to_index.emplace(std::move(key), idx);
        Candidate cand;
        cand.hr = std::move(hr);
        cand.is_expansion = is_expansion;
        cand.obj_bytes = dump_json_lossy(hydrated_ref_to_json(cand.hr)).size();
        candidates.push_back(std::move(cand));
        return idx;
    };

    // Pass 1 — primaries, in manifest order. A ref that fails identity
    // resolution is an honest unresolved entry, never a silent drop.
    for (size_t i = 0; i < refs.size(); ++i) {
        const auto& ref = refs[i];
        auto hr = engine.hydrate_reference(ref, format, project_root);
        if (!hr.error.empty() || hr.reason != RefResolution::Resolved) {
            UnresolvedRef ue;
            ue.file = ref.file;
            ue.symbol = ref.symbol;
            ue.role = ref.role;
            ue.note = ref.note;
            ue.lines = ref.line_range;
            ue.has_line_range = ref.has_line_range;
            ue.reason = hr.reason == RefResolution::Resolved
                            ? RefResolution::InvalidRef
                            : hr.reason;
            unresolved.push_back(std::move(ue));
            continue;
        }
        ref_to_candidate[i] = static_cast<int>(
            register_identity(std::move(hr.ref), /*is_expansion=*/false,
                              ref.role));
    }

    // Pass 2 — expansions, in manifest order, admitted AFTER all primaries.
    // The shared tally dedups every target against the whole working set and
    // applies the independent traversal caps (depth, visited targets).
    ExpansionTally tally;
    tally.emitted_keys = &emitted_keys;
    // Both caps bound the graph walk, not the token budget, so they hold for
    // an unbounded (max_tokens 0) load too: a manifest's `callers:N` must not
    // walk the whole caller closure just because no budget was named.
    tally.max_depth = kHydrationMaxExpansionDepth;
    tally.visited_cap = kHydrationMaxVisitedTargets;
    for (const auto& kv : key_to_index) {
        emitted_keys.insert(kv.first);
    }

    int expansions_applied = 0;
    std::vector<ExpansionError> expansion_errors;
    for (size_t i = 0; i < refs.size(); ++i) {
        const auto& ref = refs[i];
        if (ref.expansions.empty()) continue;
        int primary_idx = ref_to_candidate[i];
        if (primary_idx < 0) continue;  // primary unresolved -> nothing to seed

        HydratedRef& primary = candidates[primary_idx].hr;
        size_t dedup_before = tally.deduped.size();
        auto exp =
            engine.apply_expansions(ref, primary, format, project_root, tally);
        expansions_applied +=
            static_cast<int>(ref.expansions.size() - exp.errors.size());

        // A refused directive is surfaced with the ref it was attached to,
        // never silently dropped.
        for (auto& de : exp.errors) {
            ExpansionError ee;
            ee.file = ref.file;
            ee.symbol = ref.symbol;
            ee.role = ref.role;
            ee.directive = std::move(de.directive);
            ee.reason = std::move(de.reason);
            expansion_errors.push_back(std::move(ee));
        }

        // Newly-expanded identities (already deduplicated and registered in
        // emitted_keys by the shared tally) become expansion candidates in
        // encounter order, after every primary.
        for (auto& er : exp.expanded) {
            register_identity(std::move(er), /*is_expansion=*/true,
                              /*label=*/"");
        }
        // Targets whose identity already existed contribute a relationship to
        // the surviving entry's provenance, never a second copy of source.
        for (size_t d = dedup_before; d < tally.deduped.size(); ++d) {
            auto it = key_to_index.find(tally.deduped[d].first);
            if (it != key_to_index.end()) {
                add_provenance(candidates[it->second].hr,
                               tally.deduped[d].second);
            }
        }
    }

    // Build the final response under ONE shared serialized-JSON budget. The
    // charge is ceil(UTF-8 bytes of the full serialized context / 4) — an
    // estimate of wire size, not a model-tokenizer count.
    size_t total_primaries = 0, total_expansions = 0;
    for (const auto& c : candidates) {
        if (c.is_expansion) ++total_expansions;
        else ++total_primaries;
    }

    auto build_context = [&](const std::vector<size_t>& admitted) {
        HydratedContext ctx;
        ctx.task = manifest.task;
        ctx.unresolved = unresolved;
        ctx.expansion_errors = expansion_errors;
        absl::flat_hash_set<size_t> chosen(admitted.begin(), admitted.end());
        size_t loaded_primaries = 0, loaded_expansions = 0;
        for (const auto& idx : admitted) {
            const Candidate& c = candidates[idx];
            if (c.is_expansion) ++loaded_expansions;
            else ++loaded_primaries;
            ctx.refs.push_back(c.hr);
        }
        ctx.stats.refs_loaded = static_cast<int>(loaded_primaries);
        for (const auto& idx : admitted) {
            if (!candidates[idx].is_expansion &&
                !candidates[idx].hr.symbol.empty()) {
                ++ctx.stats.symbols_hydrated;
            }
        }
        ctx.stats.expansions_applied = expansions_applied;
        ctx.stats.unresolved_count = static_cast<int>(ctx.unresolved.size());
        ctx.stats.expansion_errors =
            static_cast<int>(ctx.expansion_errors.size());
        ctx.stats.refs_omitted =
            static_cast<int>(total_primaries - loaded_primaries);
        ctx.stats.expansions_omitted =
            static_cast<int>(total_expansions - loaded_expansions);
        ctx.stats.traversal_truncated = tally.traversal_truncated;
        const bool truncated = ctx.stats.refs_omitted > 0 ||
                               ctx.stats.expansions_omitted > 0;
        ctx.stats.truncated = truncated;
        if (truncated) {
            ctx.warnings.push_back(
                "Context truncated to fit the max_tokens budget; omitted refs "
                "and expansions are reported in stats (estimates: not a model "
                "tokenizer count).");
        }
        if (tally.traversal_truncated) {
            ctx.warnings.push_back(
                "Expansion traversal bounded by the depth/visited-target caps.");
        }
        if (!ctx.expansion_errors.empty()) {
            ctx.warnings.push_back(
                std::to_string(ctx.expansion_errors.size()) +
                " expansion directive(s) were refused; see expansion_errors.");
        }
        return ctx;
    };

    auto serialized_bytes = [](const HydratedContext& ctx) {
        return dump_json_lossy(hydrated_context_to_json(ctx)).size();
    };

    // Every index is a candidate to consider, in order (primaries first because
    // they were registered first).
    std::vector<size_t> all_indices;
    all_indices.reserve(candidates.size());
    for (size_t i = 0; i < candidates.size(); ++i) all_indices.push_back(i);

    // Fast path: unbounded, or the entire deduplicated working set fits — emit
    // everything with no truncation.
    if (!bounded) {
        HydratedContext ctx = build_context(all_indices);
        ctx.stats.tokens_approx =
            hydration_token_estimate(serialized_bytes(ctx));
        return make_json_response(hydrated_context_to_json(ctx));
    }

    {
        HydratedContext probe = build_context(all_indices);
        probe.stats.tokens_approx = max_tokens;  // reserve estimate width
        if (serialized_bytes(probe) <= byte_ceiling) {
            HydratedContext ctx = build_context(all_indices);
            ctx.stats.tokens_approx =
                hydration_token_estimate(serialized_bytes(ctx));
            return make_json_response(hydrated_context_to_json(ctx));
        }
    }

    // Greedy admit in priority order (primaries then expansions), sized against
    // the real serialized envelope plus each candidate's own ref object. The
    // truncation-reporting frame is measured with zero refs so the minimal
    // response is known to fit before any content is added.
    HydratedContext frame = build_context({});
    frame.stats.tokens_approx = max_tokens;
    const size_t frame_bytes = serialized_bytes(frame);

    if (frame_bytes > byte_ceiling) {
        // Even the minimal (empty-content) response, which must still report
        // the omissions honestly, cannot fit. Fail with a typed error rather
        // than return an oversized or clipped payload.
        nlohmann::json err;
        err["success"] = false;
        err["operation"] = "context";
        err["code"] = "budget_too_small";
        err["error"] =
            "max_tokens " + std::to_string(max_tokens) +
            " cannot fit the minimal context envelope; the smallest valid "
            "response estimates " +
            std::to_string(hydration_token_estimate(frame_bytes)) +
            " tokens";
        return {dump_json_lossy(err), true};
    }

    std::vector<size_t> admitted;
    size_t running = frame_bytes;
    for (size_t idx : all_indices) {
        const size_t cost =
            candidates[idx].obj_bytes + (admitted.empty() ? 0 : 1);
        if (running + cost > byte_ceiling) break;  // this and later are omitted
        admitted.push_back(idx);
        running += cost;
    }

    // Final exact serialize, then shrink the tail (lowest-priority, i.e. the
    // last-admitted expansion, then primary) until the reported estimate fits.
    while (true) {
        HydratedContext ctx = build_context(admitted);
        ctx.stats.tokens_approx = hydration_token_estimate(serialized_bytes(ctx));
        if (serialized_bytes(ctx) <= byte_ceiling) {
            return make_json_response(hydrated_context_to_json(ctx));
        }
        if (admitted.empty()) {
            // Should be unreachable (frame fit above), but never emit an
            // oversized payload.
            nlohmann::json err;
            err["success"] = false;
            err["operation"] = "context";
            err["code"] = "budget_too_small";
            err["error"] = "max_tokens " + std::to_string(max_tokens) +
                           " cannot fit the minimal context envelope";
            return {dump_json_lossy(err), true};
        }
        admitted.pop_back();
    }
}

}  // namespace mcp
}  // namespace lci
