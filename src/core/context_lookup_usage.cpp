// C++ port of the usage section of internal/core/context_lookup.go
// (context_lookup_usage.go: fillUsageAnalysis + its live getters). Only the
// getters that read EnhancedSymbol/live-index data are ported; the Go file's
// tree-sitter AST helpers (findFunctionNode/countDecisionPoints/
// countCognitiveComplexity/findFunctionBody/countNonEmptyLines/
// findAndCountParameters/countParametersInNode/countIdentifiersInParameter/
// countParametersFromText/isGoTypeKeyword/findMaxNestingDepth/
// calculateMatchNestingDepth) are dead under the index-driven live path and
// are intentionally NOT ported (see the CLX port map, comment
// 01KXCYNRCFJECKP5EVTZ9A75B7).
//
// fan_in / call_frequency are read from the pinned snapshot's incoming Call
// edges of the target: call_frequency counts call SITES, fan_in counts the
// distinct enclosing symbols those sites sit in. They read the same edges
// direct_relationships.caller_functions lists; that list keeps only the
// function/method callers, so fan_in can exceed its length.
//
// test_coverage reads find_test_references (defined here): the references
// into the target from files the path classifier tags `test`.

#include <lci/core/context_lookup.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>

#include <absl/container/flat_hash_set.h>

#include <lci/path_classifier.h>

#include <lci/core/reference_tracker.h>
#include <lci/idcodec.h>
#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>
#include <lci/symbol.h>

namespace lci {

namespace {

using Snapshot = ReferenceTracker::Snapshot;
using SymbolHandle = Snapshot::SymbolHandle;

// Resolves the target symbol by (name, file, type) — same lookup shape as
// the sibling S4/S5/S7 files' resolve_target/find_target.
SymbolHandle find_target(const Snapshot& snap, const CodeObjectID& oid) {
    for (const auto& sym : snap.find_symbols_by_name(oid.name)) {
        if (sym->symbol.file_id != oid.file_id) continue;
        if (sym->symbol.type != oid.type) continue;
        return sym;
    }
    return nullptr;
}

bool is_function_or_method(SymbolType type) {
    return type == SymbolType::Function || type == SymbolType::Method;
}

// extractModuleFromPath (context_lookup_structure.go / duplicated locally per
// this codebase's established convention of per-TU static helpers — see
// context_lookup_structure.cpp's identically-named helper). A "src" substring
// in the containing directory switches module to the path remainder after
// "src"; otherwise module falls back to the containing directory's base name.
std::string extract_module_from_path(const std::string& file_path) {
    std::filesystem::path dir_path =
        std::filesystem::path(file_path).parent_path();
    std::string dir = dir_path.string();
    auto pos = dir.find("src");
    if (pos != std::string::npos) {
        std::string after = dir.substr(pos + 3);
        if (!after.empty() && after.front() == '/') after.erase(0, 1);
        return after;
    }
    std::string base = dir_path.filename().string();
    return base.empty() ? "." : base;
}

// countParameters (context_lookup_usage.go:526). ParameterCount from the
// indexed symbol is the primary source; the fallback parses the signature's
// parenthesized parameter list by counting commas (Go's
// countParametersFromText heuristic, simplified to the comma-count shortcut
// Go's own countParameters function actually uses inline).
int count_parameters(const EnhancedSymbol& sym) {
    if (sym.parameter_count > 0) return static_cast<int>(sym.parameter_count);
    if (!sym.signature.empty() &&
        sym.signature.find('(') != std::string::npos) {
        int commas = static_cast<int>(
            std::count(sym.signature.begin(), sym.signature.end(), ','));
        return commas + 1;
    }
    return 0;
}

// calculateComplexityMetrics (context_lookup_usage.go:124). Only computed for
// Function/Method objects; every field zeroes for other types (matching each
// individual Go helper's own type gate).
ComplexityMetrics calculate_complexity_metrics(const Snapshot& snap,
                                               const CodeObjectID& oid) {
    ComplexityMetrics metrics;
    if (!is_function_or_method(oid.type)) return metrics;

    auto target = find_target(snap, oid);
    if (target == nullptr) {
        metrics.cyclomatic_complexity = 1;  // Go default when unresolved.
        return metrics;
    }

    metrics.cyclomatic_complexity = target->complexity;
    // calculateCognitiveComplexity's live-path fallback reads the SAME
    // EnhancedSymbol.Complexity field as cyclomatic (context_lookup_usage.go:
    // 292-317) — the AST-walking cognitive-complexity counter is dead under
    // this index-driven path.
    metrics.cognitive_complexity = target->complexity;
    if (target->symbol.end_line > target->symbol.line) {
        metrics.line_count = target->symbol.end_line - target->symbol.line;
    }
    metrics.parameter_count = count_parameters(*target);
    // calculateNestingDepth: complexity/2 heuristic, gated on complexity>1.
    if (target->complexity > 1) metrics.nesting_depth = target->complexity / 2;
    return metrics;
}

// Call traffic into `target`: every live Call edge counts as one site, and
// each distinct non-zero enclosing symbol as one caller. A site at file scope
// (source 0) is call traffic but has no caller symbol to count.
struct CallTraffic {
    int fan_in{};
    int64_t call_sites{};
};

CallTraffic count_call_traffic(const Snapshot& snap, SymbolID target) {
    CallTraffic traffic;
    auto it = snap.incoming_refs.find(target);
    if (it == snap.incoming_refs.end()) return traffic;
    absl::flat_hash_set<SymbolID> callers;
    callers.reserve(it->second.size());
    for (uint64_t ref_id : it->second) {
        const StoredRef* ref = snap.find_ref(ref_id);
        if (ref == nullptr || ref->type != ReferenceType::Call) continue;
        ++traffic.call_sites;
        if (ref->source_symbol != 0) callers.insert(ref->source_symbol);
    }
    traffic.fan_in = static_cast<int>(callers.size());
    return traffic;
}

// assessBreakingChangeRisk (context_lookup_usage.go:922).
std::string assess_breaking_change_risk(int fan_in, int fan_out) {
    if (fan_in > 10 || fan_out > 10) return "high";
    if (fan_in > 3 || fan_out > 3) return "medium";
    return "low";
}

// findDependentComponents (context_lookup_usage.go:937). Extracts one module
// name per caller (via its file path), deduped, in first-seen order — reuses
// ctx.direct_relationships.caller_functions (already computed by S3's
// fill_direct_relationships, which runs before this section) rather than
// re-deriving the caller list a second time (trap 8 hoist convention).
std::vector<std::string> find_dependent_components(
    const std::vector<ObjectReference>& caller_functions,
    MasterIndex& indexer) {
    std::vector<std::string> dependents;
    absl::flat_hash_set<std::string> seen;
    for (const auto& caller : caller_functions) {
        std::string path = indexer.get_file_path(caller.object_id.file_id);
        if (path.empty()) continue;
        std::string module = extract_module_from_path(path);
        if (seen.insert(module).second) dependents.push_back(std::move(module));
    }
    return dependents;
}

// isPublicAPI (context_lookup_usage.go:1033): exported names start uppercase
// (and are not underscore-prefixed).
bool is_public_api(const std::string& name) {
    if (name.empty()) return false;
    if (name.front() == '_') return false;
    return std::isupper(static_cast<unsigned char>(name.front())) != 0;
}

// calculateImpactScore (context_lookup_usage.go:957).
int calculate_impact_score(int fan_in, int fan_out, int cyclomatic,
                           const std::string& name) {
    int score = 1;
    score += std::min(fan_in / 2, 5);
    score += std::min(fan_out / 2, 3);
    if (cyclomatic > 10) score += 2;
    if (is_public_api(name)) score += 2;
    return std::min(score, 10);
}

// analyzeChangeImpact (context_lookup_usage.go:150).
ChangeImpactInfo analyze_change_impact(
    const CodeObjectContext& ctx, int fan_in, int fan_out,
    int cyclomatic, MasterIndex& indexer) {
    ChangeImpactInfo impact;
    impact.breaking_change_risk = assess_breaking_change_risk(fan_in, fan_out);
    impact.dependent_components = find_dependent_components(
        ctx.direct_relationships.caller_functions, indexer);
    impact.estimated_impact =
        calculate_impact_score(fan_in, fan_out, cyclomatic, ctx.object_id.name);
    return impact;
}

TestCoverageInfo collect_test_coverage(const Snapshot& snap,
                                       MasterIndex& indexer,
                                       SymbolID target) {
    TestCoverageInfo coverage;
    TestReferences tests = find_test_references(snap, indexer, target);
    coverage.has_tests = !tests.files.empty();
    const std::string& root = indexer.config().project.root;
    coverage.test_file_paths.reserve(tests.files.size());
    for (FileID fid : tests.files) {
        coverage.test_file_paths.emplace_back(
            relative_to_root(indexer.get_file_path(fid), root));
    }
    std::sort(coverage.test_file_paths.begin(), coverage.test_file_paths.end());
    coverage.test_functions.reserve(tests.symbols.size());
    for (SymbolID id : tests.symbols) {
        auto sym = snap.get_enhanced_symbol(id);
        if (sym == nullptr) continue;
        ObjectReference ref;
        ref.object_id.file_id = sym->symbol.file_id;
        ref.object_id.symbol_id = encode_symbol_id(sym->id);
        ref.object_id.name = std::string(sym->symbol.name);
        ref.object_id.type = sym->symbol.type;
        ref.location = {sym->symbol.file_id, sym->symbol.line,
                        sym->symbol.column};
        ref.context = "test";
        ref.confidence = 1.0;
        coverage.test_functions.push_back(std::move(ref));
    }
    return coverage;
}

}  // namespace

TestReferences find_test_references(const Snapshot& snap,
                                    const MasterIndex& indexer,
                                    SymbolID target) {
    TestReferences out;
    PathAttrId test_attr{};
    const bool has_test_attr =
        indexer.attr_registry().find("test", test_attr);
    auto it = snap.incoming_refs.find(target);
    if (it == snap.incoming_refs.end()) return out;
    absl::flat_hash_set<SymbolID> symbols;
    absl::flat_hash_set<FileID> files;
    // A file's attribute is fixed for the snapshot; memoize the last verdict
    // because a target's incoming refs cluster by file.
    FileID last_file = 0;
    bool last_is_test = false;
    for (uint64_t ref_id : it->second) {
        const StoredRef* ref = snap.find_ref(ref_id);
        if (ref == nullptr || ref->source_symbol == target) continue;
        const auto file = static_cast<FileID>(ref_id >> 32);
        if (file != last_file) {
            last_file = file;
            last_is_test =
                has_test_attr && indexer.get_file_attr(file) == test_attr;
        }
        // Tests written beside the code (Rust #[cfg(test)]) sit in files no
        // path rule can tell apart: the symbol carries the mark.
        if (!last_is_test) {
            const EnhancedSymbol* source =
                snap.symbols.get(ref->source_symbol);
            if (source == nullptr || !source->symbol.test_scaffold) continue;
        }
        files.insert(file);
        if (ref->source_symbol != 0) symbols.insert(ref->source_symbol);
    }
    out.symbols.assign(symbols.begin(), symbols.end());
    std::sort(out.symbols.begin(), out.symbols.end());
    out.files.assign(files.begin(), files.end());
    std::sort(out.files.begin(), out.files.end());
    return out;
}

// Populates ctx.usage_analysis. Mirrors Go's fillUsageAnalysis dispatch,
// reading ctx.object_id (refreshed by fill_basic_info) and
// ctx.direct_relationships (already filled by S3 — see trap 8/hoist note on
// find_dependent_components).
void fill_usage_analysis(CodeObjectContext& ctx, const Snapshot& snap,
                         MasterIndex& indexer) {
    UsageAnalysis& usage = ctx.usage_analysis;

    if (auto target = decode_symbol_id(ctx.object_id.symbol_id)) {
        CallTraffic traffic = count_call_traffic(snap, *target);
        usage.call_frequency = traffic.call_sites;
        usage.fan_in = traffic.fan_in;
        usage.test_coverage = collect_test_coverage(snap, indexer, *target);
    }
    usage.fan_out =
        static_cast<int>(ctx.direct_relationships.called_functions.size());

    usage.complexity_metrics = calculate_complexity_metrics(snap, ctx.object_id);
    usage.change_impact =
        analyze_change_impact(ctx, usage.fan_in, usage.fan_out,
                              usage.complexity_metrics.cyclomatic_complexity,
                              indexer);
}

}  // namespace lci
