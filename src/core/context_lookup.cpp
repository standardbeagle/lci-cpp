#include <lci/core/context_lookup.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <string>

#include <absl/container/flat_hash_set.h>

#include <lci/core/portable.h>
#include <lci/core/reference_tracker.h>
#include <lci/idcodec.h>
#include <lci/indexing/master_index.h>
#include <lci/symbol.h>

namespace lci {

// Defined in context_lookup_relationships.cpp (CLX S3). Fills
// ctx.direct_relationships from the pinned snapshot ONLY — every id in the
// section comes from the caller's generation (call-graph edges included).
void fill_direct_relationships(CodeObjectContext& ctx,
                               const ReferenceTracker::Snapshot& snap,
                               double threshold);

// Defined in context_lookup_variables.cpp (CLX S4). Fills ctx.variable_context
// from the pinned snapshot. Declared here (not in the header) to keep
// context_lookup.h free of the heavy reference_tracker.h include; both TUs see
// ReferenceTracker::Snapshot, so the linker enforces the signature.
void fill_variable_context(CodeObjectContext& ctx,
                           const ReferenceTracker::Snapshot& snap);

// Defined in context_lookup_structure.cpp (CLX S5). Fills
// ctx.structure_context from the pinned snapshot plus the indexer (needed for
// file-path resolution).
void fill_structure_context(CodeObjectContext& ctx,
                            const ReferenceTracker::Snapshot& snap,
                            MasterIndex& indexer);

// Defined in context_lookup_semantic.cpp (CLX S6). Fills ctx.semantic_context
// from the pinned snapshot plus the indexer; propagator/annotator are
// OPTIONAL (nil-tolerant) collaborators the engine may not have wired.
void fill_semantic_context(CodeObjectContext& ctx,
                           const ReferenceTracker::Snapshot& snap,
                           MasterIndex& indexer, GraphPropagator* propagator,
                           SemanticAnnotator* annotator);

// Defined in context_lookup_usage.cpp (CLX S6). Fills ctx.usage_analysis from
// the pinned snapshot plus the indexer (needed for dependent-component module
// resolution); reads ctx.direct_relationships (already filled by S3) rather
// than re-deriving the caller list.
void fill_usage_analysis(CodeObjectContext& ctx,
                         const ReferenceTracker::Snapshot& snap,
                         MasterIndex& indexer);

// Defined in context_lookup_ai.cpp (CLX S8). Fills ctx.ai_context by reading
// sections already populated above (relationships/semantic/usage/structure)
// rather than recomputing anything. No snapshot/indexer needed. Gated
// wholesale on `include_ai_text` — false leaves the whole section empty.
void fill_ai_context(CodeObjectContext& ctx, bool include_ai_text);

namespace {

// Formats now() as an RFC3339 UTC timestamp. generated_at is time.Now() in Go
// and never appears in a deterministic golden, so a UTC "Z" form is sufficient
// (the local-offset form Go emits is not load-bearing for parity).
std::string now_rfc3339_utc() {
    auto tp = std::chrono::system_clock::now();
    auto secs = std::chrono::time_point_cast<std::chrono::seconds>(tp);
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(tp - secs)
                  .count();
    std::time_t t = std::chrono::system_clock::to_time_t(secs);
    std::tm tm{};
    if (!portable::gmtime_utc(t, tm)) return std::string{};
    char buf[48];
    int n = std::snprintf(buf, sizeof(buf),
                          "%04d-%02d-%02dT%02d:%02d:%02d.%09ldZ",
                          tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                          tm.tm_hour, tm.tm_min, tm.tm_sec,
                          static_cast<long>(ns));
    if (n <= 0) return std::string{};
    return std::string(buf, static_cast<size_t>(n));
}

}  // namespace

bool ContextLookupEngine::fill_basic_info(CodeObjectContext& ctx,
                                          const EnhancedSymbol& sym) const {
    // Refresh identity from the authoritative symbol (the caller-supplied
    // CodeObjectID may carry a stale name/type).
    ctx.object_id.file_id = sym.symbol.file_id;
    ctx.object_id.name = std::string(sym.symbol.name);
    ctx.object_id.type = sym.symbol.type;
    ctx.object_id.symbol_id = encode_symbol_id(sym.id);

    ctx.signature = sym.signature.empty() ? std::string(sym.symbol.name)
                                          : std::string(sym.signature);
    ctx.documentation = std::string(sym.doc_comment);
    ctx.location.file_id = sym.symbol.file_id;
    ctx.location.line = sym.symbol.line;
    ctx.location.column = sym.symbol.column;
    return true;
}

CodeObjectContext ContextLookupEngine::get_context(
    const CodeObjectID& object_id, bool& ok, ContextSections sections) const {
    return get_context(object_id, ok, indexer_.ref_tracker().pin(), sections);
}

CodeObjectContext ContextLookupEngine::get_context(
    const CodeObjectID& object_id, bool& ok,
    std::shared_ptr<const ReferenceTracker::Snapshot> pinned,
    ContextSections sections) const {
    ok = false;
    CodeObjectContext ctx;
    ctx.object_id = object_id;
    ctx.sections = sections;
    ctx.generated_at = now_rfc3339_utc();
    ctx.context_version = "1.1.0";

    LookupDiagnostics& diag = ctx.diagnostics;

    // RCU: the snapshot is pinned ONCE (by the caller or here) and every fill
    // reads from this frozen generation; re-pinning per section could straddle
    // a concurrent reindex generation.
    auto snap = std::move(pinned);
    diag.symbol_index_ready = snap != nullptr;
    diag.ref_tracker_ready = snap != nullptr;
    // Same predicate as ReferenceTracker::has_relationships(), evaluated on
    // the pinned generation: a caller that injected an older pin must not
    // get a diagnostic flag from a newer one, and the 2-arg path already
    // pins the live snapshot here anyway.
    diag.call_graph_populated =
        snap != nullptr && (!snap->incoming_refs.empty() ||
                            !snap->outgoing_refs.empty() ||
                            snap->stats.total_references > 0);
    if (!diag.call_graph_populated) {
        diag.add_error({"CALL_GRAPH_EMPTY",
                        "call graph index is empty - relationships not indexed",
                        "relationships", /*fatal=*/false});
        diag.add_warning(
            "Call graph is empty - relationship queries will return no data. "
            "Ensure full indexing is complete.");
    }

    // Resolve the target symbol ONCE (trap 8: hoist target resolution instead
    // of rescanning per section). basic_info is FATAL on a miss.
    auto decoded = decode_symbol_id(object_id.symbol_id);
    ReferenceTracker::Snapshot::SymbolHandle sym;
    if (decoded && snap) sym = snap->get_enhanced_symbol(*decoded);
    if (sym == nullptr) {
        diag.add_error({"SYMBOL_NOT_FOUND",
                        "symbol not found in index", "object_id",
                        /*fatal=*/true});
        return ctx;  // ok stays false — fatal.
    }

    using Clock = std::chrono::steady_clock;
    auto micros_since = [](Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   Clock::now() - start)
            .count();
    };
    auto start = Clock::now();
    fill_basic_info(ctx, *sym);
    ctx.timings.basic_info_us = micros_since(start);

    // Fill closure: a section is filled when requested or when a requested
    // section reads it. ai reads relationships/semantic/structure/usage;
    // usage reads relationships (dependent components from the callers).
    ContextSections fill = sections;
    if (fill.has(ContextSection::Ai)) {
        fill.add(ContextSection::Relationships);
        fill.add(ContextSection::Semantic);
        fill.add(ContextSection::Structure);
        fill.add(ContextSection::Usage);
    }
    if (fill.has(ContextSection::Usage)) fill.add(ContextSection::Relationships);
    ctx.timings.filled = fill;

    auto timed = [&](ContextSection section, auto&& fill_fn) {
        if (!fill.has(section)) return;
        auto t0 = Clock::now();
        fill_fn();
        ctx.timings.section_us[static_cast<int>(section)] = micros_since(t0);
    };
    // Order matters: usage reads relationships, ai reads everything before it.
    timed(ContextSection::Relationships, [&] {
        fill_direct_relationships(ctx, *snap, confidence_threshold());
    });
    timed(ContextSection::Variables, [&] { fill_variable_context(ctx, *snap); });
    timed(ContextSection::Semantic, [&] {
        fill_semantic_context(ctx, *snap, indexer_, graph_propagator_,
                              semantic_annotator_);
    });
    timed(ContextSection::Structure,
          [&] { fill_structure_context(ctx, *snap, indexer_); });
    timed(ContextSection::Usage,
          [&] { fill_usage_analysis(ctx, *snap, indexer_); });
    timed(ContextSection::Ai,
          [&] { fill_ai_context(ctx, include_ai_text()); });

    ok = true;
    return ctx;
}

void ContextLookupEngine::sort_by_confidence_desc(
    std::vector<ObjectReference>& refs) {
    std::stable_sort(refs.begin(), refs.end(),
                     [](const ObjectReference& a, const ObjectReference& b) {
                         return a.confidence > b.confidence;
                     });
}

std::vector<ObjectReference> ContextLookupEngine::filter_high_confidence(
    const std::vector<ObjectReference>& refs, double threshold) {
    std::vector<ObjectReference> out;
    out.reserve(refs.size());
    for (const auto& ref : refs) {
        if (ref.confidence >= threshold) out.push_back(ref);
    }
    return out;
}

std::string ContextLookupEngine::parse_sections(
    const std::vector<std::string>& include_sections,
    const std::vector<std::string>& exclude_sections, ContextSections& out) {
    auto lookup = [](const std::string& name, ContextSection& section) {
        for (int i = 0; i < kContextSectionCount; ++i) {
            if (kContextSectionNames[i] == name) {
                section = static_cast<ContextSection>(i);
                return true;
            }
        }
        return false;
    };
    auto unknown = [](const std::string& name) {
        std::string msg = "unknown section '" + name + "'; valid sections:";
        for (int i = 0; i < kContextSectionCount; ++i) {
            msg += i == 0 ? " " : ", ";
            msg += kContextSectionNames[i];
        }
        return msg;
    };
    // "callers" and "callees" name the call hierarchy, which the
    // relationships section holds: asking for one asks for that section.
    // Excluding one only hides the hierarchy (the MCP handler's part).
    const auto is_hierarchy = [](const std::string& name) {
        return name == "callers" || name == "callees";
    };
    ContextSections result = include_sections.empty()
                                 ? ContextSections::all()
                                 : ContextSections::none();
    ContextSection section{};
    for (const auto& name : include_sections) {
        if (is_hierarchy(name)) {
            result.add(ContextSection::Relationships);
            continue;
        }
        if (!lookup(name, section)) return unknown(name);
        result.add(section);
    }
    for (const auto& name : exclude_sections) {
        if (is_hierarchy(name)) continue;
        if (!lookup(name, section)) return unknown(name);
        result.remove(section);
    }
    out = result;
    return {};
}

void ContextLookupEngine::dedup_references(std::vector<ObjectReference>& refs) {
    absl::flat_hash_set<std::string> seen;
    seen.reserve(refs.size());
    std::vector<ObjectReference> out;
    out.reserve(refs.size());
    for (auto& ref : refs) {
        std::string key = ref.object_id.symbol_id + '\0' + ref.context;
        if (seen.insert(std::move(key)).second) out.push_back(std::move(ref));
    }
    refs = std::move(out);
}

}  // namespace lci
