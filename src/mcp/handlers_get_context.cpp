#include <lci/mcp/handlers_core.h>

#include <lci/mcp/handlers_core_shared.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/container/inlined_vector.h>
#include <nlohmann/json-schema.hpp>
#include <rapidfuzz/distance/Levenshtein.hpp>
#include <re2/re2.h>

#include <lci/analysis/side_effect_analyzer.h>
#include <lci/core/context_lookup.h>
#include <lci/core/graph_propagator.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/element_levels.h>
#include <lci/core/symbol_source.h>
#include <lci/core/semantic_annotator.h>
#include <lci/idcodec.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/schemas/search.h>  // generated: kSEARCH_SCHEMA
#include <lci/mcp/validation.h>
#include <lci/scope.h>
#include <lci/search/search_engine.h>
#include <lci/search/search_options.h>
#include <lci/version.h>  // generated: lci::kVersion

namespace lci {
namespace mcp {


// -- get_context helpers -----------------------------------------------------
//
// Go's get_context handler does parameter normalization up-front
// (handlers.go:2074 NormalizeContextParams + extractObjectIDFromCodeInsight).
// We replicate the cheap, non-engine surfaces here: alias remap, oid=
// extraction, and a workflow-error response for the symbol+path "auto search"
// pattern (we don't have AutoSearch yet — fail-fast with a clear hint).

/// Aliases user-typed parameter names to the canonical `id`. Mutates `params`
/// in place. Returns true if any alias was rewritten.
/// Go parity: NormalizeContextParams.
bool normalize_context_params(nlohmann::json& params) {
    if (!params.is_object()) return false;
    bool rewrote = false;
    static const std::vector<std::string> kIdAliases = {
        "symbol_id", "object_id", "object_ids", "oid"};
    if (!params.contains("id")) {
        for (const auto& a : kIdAliases) {
            if (params.contains(a)) {
                params["id"] = params[a];
                params.erase(a);
                rewrote = true;
                break;
            }
        }
    } else {
        // Strip aliases even if `id` is set — Go drops them silently.
        for (const auto& a : kIdAliases) params.erase(a);
    }
    return rewrote;
}

/// Extracts trailing comma-separated object IDs from strings like
/// "oid=ABC,XY,DE". Go parity: extractObjectIDFromCodeInsight via regex
/// `oid=([A-Za-z0-9,]+)`. RE2 here, not std::regex.
namespace {

std::vector<std::string> extract_oid_prefix(std::string_view s) {
    std::vector<std::string> out;
    static const RE2 kOidRe(R"(oid=([A-Za-z0-9,]+))");
    re2::StringPiece input(s.data(), s.size());
    re2::StringPiece captured;
    while (RE2::FindAndConsume(&input, kOidRe, &captured)) {
        std::string_view csv(captured.data(), captured.size());
        size_t start = 0;
        while (start <= csv.size()) {
            auto end = csv.find(',', start);
            std::string_view tok = (end == std::string_view::npos)
                                       ? csv.substr(start)
                                       : csv.substr(start, end - start);
            if (!tok.empty()) out.emplace_back(tok);
            if (end == std::string_view::npos) break;
            start = end + 1;
        }
    }
    return out;
}

/// The names `mode` takes; an empty mode is no mode.
constexpr std::string_view kContextModes[] = {
    "full", "quick", "relationships", "semantic", "usage", "variables"};

}  // namespace

std::string apply_context_lookup_mode(nlohmann::json& params) {
    if (!params.is_object()) return {};
    std::string mode = params.value("mode", "");
    if (mode.empty()) return {};  // No mode → no preset.
    auto set_if_unset = [&](const char* key, auto val) {
        if (!params.contains(key)) params[key] = val;
    };
    if (mode == "full") {
        if (!params.contains("max_depth") ||
            params["max_depth"].get<int>() == 0) {
            params["max_depth"] = 5;
        }
        set_if_unset("include_ai_text", true);
    } else if (mode == "quick") {
        params["max_depth"] = 2;
        params["include_ai_text"] = false;
        if (!params.contains("include_sections")) {
            params["include_sections"] = {"relationships", "structure"};
        }
    } else if (mode == "relationships") {
        if (!params.contains("include_sections")) {
            params["include_sections"] = {"relationships"};
        }
    } else if (mode == "semantic") {
        if (!params.contains("include_sections")) {
            params["include_sections"] = {"semantic", "ai"};
        }
    } else if (mode == "usage") {
        if (!params.contains("include_sections")) {
            params["include_sections"] = {"usage"};
        }
    } else if (mode == "variables") {
        if (!params.contains("include_sections")) {
            params["include_sections"] = {"variables"};
        }
    } else {
        std::string error = "unknown mode '" + mode + "'; valid modes:";
        const char* separator = " ";
        for (const std::string_view name : kContextModes) {
            error += separator;
            error += name;
            separator = ", ";
        }
        return error;
    }
    return {};
}

namespace {

/// Whether include/exclude_sections let the call hierarchy through. The
/// relationships section holds it, and "callers" and "callees" name it too.
bool wants_call_hierarchy(const nlohmann::json& params) {
    const auto names_it = [&](const char* list) {
        const auto it = params.find(list);
        return it != params.end() && it->is_array() &&
               std::any_of(it->begin(), it->end(), [](const auto& v) {
                   return v == "relationships" || v == "callers" ||
                          v == "callees";
               });
    };
    const auto include = params.find("include_sections");
    const bool all_included = include == params.end() ||
                              !include->is_array() || include->empty();
    return (all_included || names_it("include_sections")) &&
           !names_it("exclude_sections");
}

/// Returns the response shape for the auto-search workflow (symbol + path
/// provided instead of id). By design we return a clear workflow hint rather
/// than running the search server-side (Karpathy #6 — fail-fast, not empty),
/// mirroring Go's positive _auto_search_triggered payload.
// Go parity: autoSearchAndReturnContext (handlers.go ~2038). When a caller
// passes symbol+path but no id, return a positive workflow-hint payload that
// guides them through search -> object_id -> get_context. Not an error: the
// shape matches Go's map exactly so MCP clients can branch on
// `_auto_search_triggered`.
nlohmann::json autosearch_workflow_hint(const std::string& symbol,
                                        const std::string& path) {
    nlohmann::json data;
    data["_auto_search_triggered"] = true;
    data["symbol"] = symbol;
    data["path"] = path;
    data["message"] =
        "Auto-search is now supported! Use the search tool first, then "
        "get_context with the object_id.";
    data["workflow"] = {
        "1. Search: search {\"pattern\": \"" + symbol + "\"}",
        "2. Find object_id (o=XX) in search results",
        "3. Get context: get_context {\"id\": \"XX\"}",
    };
    data["example_search"] =
        "{\"pattern\": \"" + symbol + "\", \"max\": 5}";
    data["hint"] =
        "The search tool will return results with object_id (o=XX) that you "
        "can use with get_context";
    return data;
}


/// Call tree nodes one answer holds at most, over all its symbols.
constexpr int kMaxCallTreeNodes = 10000;
/// Ids one request may ask the call hierarchy of.
constexpr size_t kMaxHierarchyIds = 100;

// Adds the call hierarchy of `sym` to its context entry: caller and callee
// names, the lines that hold its name, and the callee tree to `max_depth`
// levels. `node_budget` is what the trees of one request may still hold
// together; a tree cut short by it says so in `call_tree_truncated`.
void attach_call_hierarchy(nlohmann::json& ctx, const EnhancedSymbol& sym,
                           ElementLevels& levels,
                           const ReferenceTracker::Snapshot& snap,
                           int max_depth, int& node_budget) {
    // `callers` above is the INTEGER count and must stay an integer across
    // every mode (MCP-4). The name list is a distinct field so the two never
    // collide.
    levels.caller_names(ctx, sym, "caller_names");
    levels.callee_names(ctx, sym);
    // A call whose receiver type is unknown has no caller name here: the
    // lines that hold the name say how much there is.
    levels.lines_with_name(ctx, sym);

    // Recursive call tree to `max_depth` levels. Cycle detection via visited
    // set keyed on SymbolID. A node's children are what its own calls resolve
    // to; a call that resolves to nothing is a leaf under its name.
    bool truncated = false;
    const auto take_node = [&] {
        if (node_budget <= 0) {
            truncated = true;
            return false;
        }
        --node_budget;
        return true;
    };
    std::function<nlohmann::json(const EnhancedSymbol*, int,
                                 absl::flat_hash_set<uint64_t>&)>
        build_tree;
    build_tree = [&](const EnhancedSymbol* node, int depth,
                     absl::flat_hash_set<uint64_t>& visited)
        -> nlohmann::json {
        nlohmann::json t;
        if (node == nullptr) return t;
        t["root"] = std::string(node->symbol.name);
        nlohmann::json kids = nlohmann::json::array();
        if (depth <= 0) {
            t["children"] = std::move(kids);
            return t;
        }
        const auto calls = snap.get_symbol_references(node->id, "outgoing");
        for (const auto& callee : snap.get_callee_names(node->id)) {
            absl::InlinedVector<SymbolID, 1> targets;
            for (const auto& call : calls) {
                if (call.type == ReferenceType::Call &&
                    call.target_symbol != 0 &&
                    call.referenced_name == callee &&
                    std::find(targets.begin(), targets.end(),
                              call.target_symbol) == targets.end()) {
                    targets.push_back(call.target_symbol);
                }
            }
            if (targets.empty()) {
                if (!take_node()) break;
                kids.push_back(
                    {{"root", callee}, {"children", nlohmann::json::array()}});
                continue;
            }
            for (const SymbolID target : targets) {
                const auto child = snap.get_enhanced_symbol(target);
                if (child == nullptr) continue;
                if (!take_node()) break;
                if (!visited.insert(static_cast<uint64_t>(target)).second) {
                    kids.push_back({{"root", callee},
                                    {"children", nlohmann::json::array()},
                                    {"cycle", true}});
                    continue;
                }
                kids.push_back(build_tree(child.get(), depth - 1, visited));
            }
        }
        t["children"] = std::move(kids);
        return t;
    };
    absl::flat_hash_set<uint64_t> visited;
    visited.insert(static_cast<uint64_t>(sym.id));
    // max_depth counts callee levels below the root, so the root's own call
    // gets the whole budget.
    ctx["call_tree"] = build_tree(&sym, max_depth, visited);
    if (truncated) ctx["call_tree_truncated"] = true;
}

// A mode or section request gets, for its first target, the rich
// CodeObjectContext of the ContextLookupEngine as `context`, with `metadata`
// and `performance` beside it. A bare lookup keeps the compact envelope only.
void attach_rich_context(
    nlohmann::json& response, const EnhancedSymbol& target,
    const nlohmann::json& p, ContextSections sections,
    const std::shared_ptr<const ReferenceTracker::Snapshot>& snap,
    MasterIndex& indexer, GraphPropagator* propagator,
    SemanticAnnotator* sem_annotator) {
    const auto non_empty = [&](const char* key) {
        return p.contains(key) && p[key].is_array() && !p[key].empty();
    };
    if (p.value("mode", "") != "full" && !non_empty("include_sections") &&
        !non_empty("exclude_sections")) {
        return;
    }
    ContextLookupEngine engine(indexer);
    engine.set_include_ai_text(p.value("include_ai_text", true));
    // Without these, propagation_labels/criticality/annotator fields are
    // always empty although McpRuntime seeds and runs a propagator at warmup.
    if (propagator) engine.set_graph_propagator(propagator);
    if (sem_annotator) engine.set_semantic_annotator(sem_annotator);
    if (p.contains("confidence_threshold")) {
        engine.set_confidence_threshold(
            p["confidence_threshold"].get<double>());
    }
    CodeObjectID oid;
    oid.file_id = target.symbol.file_id;
    oid.symbol_id = encode_symbol_id(target.id);
    oid.name = std::string(target.symbol.name);
    oid.type = target.symbol.type;
    bool ok = false;
    const auto start = std::chrono::steady_clock::now();
    const CodeObjectContext context =
        engine.get_context(oid, ok, snap, sections);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count();
    response["context"] = context.to_json();

    const auto stats = indexer.get_stats();
    response["metadata"] = {
        {"processed_files", stats.total_files},
        {"index_size", stats.total_symbols},
        {"server_version", std::string(kVersion)},
    };
    // component_breakdown: measured time of each filled section
    // (steady_clock around each fill in the engine).
    response["performance"] = {
        {"total_time_ms", elapsed_ms},
        {"component_breakdown", context.timings.to_json()},
    };
}

}  // namespace

// -- handle_get_context -------------------------------------------------------

// Builds the Go PurityInfo JSON block (server.go:386) for a function/method
// from its SideEffectInfo. Effect lists and reasons are omitted when empty
// (omitempty parity).
nlohmann::json purity_to_json(const SideEffectInfo& info) {
    nlohmann::json purity;
    purity["is_pure"] = info.is_pure;
    purity["purity_score"] = info.purity_score;
    if (!info.unknown_calls.empty()) {
        purity["unknown_calls"] = info.unknown_calls;
    }
    purity["confidence"] = std::string(to_string(info.confidence));
    auto local = categories_to_strings(info.categories);
    if (!local.empty()) purity["local_effects"] = std::move(local);
    auto transitive = categories_to_strings(info.transitive_categories);
    if (!transitive.empty()) purity["transitive_effects"] = std::move(transitive);
    if (!info.impurity_reasons.empty()) {
        purity["reasons"] = info.impurity_reasons;
    }
    return purity;
}

// Attaches a `purity` block to a function/method context when an analyzer is
// wired. Go's getPurityInfo (handlers.go:2433) only runs for Function/Method
// and returns nil (field omitted) when no propagator/report exists.
void attach_purity(nlohmann::json& ctx, const EnhancedSymbol& sym,
                   MasterIndex& indexer, const SideEffectAnalyzer* analyzer) {
    if (analyzer == nullptr) return;
    if (sym.symbol.type != SymbolType::Function &&
        sym.symbol.type != SymbolType::Method) {
        return;
    }
    auto info = analyzer->get_result(
        indexer.get_file_path(sym.symbol.file_id), sym.symbol.line,
        sym.symbol.column);
    if (info == nullptr) return;
    ctx["purity"] = purity_to_json(*info);
}

// Go ObjectContext (internal/mcp/server.go): definition falls back to the
// symbol name when no signature is available; signature is `omitempty`.
nlohmann::json build_object_context(const EnhancedSymbol& sym,
                                    MasterIndex& indexer,
                                    const ReferenceTracker::Snapshot& snap,
                                    ElementLevels& levels,
                                    const SideEffectAnalyzer* analyzer) {
    nlohmann::json ctx;
    ElementLevels::id(ctx, sym);
    ElementLevels::signature(ctx, sym);
    ctx["file_path"] = std::string(relative_to_root(
        indexer.get_file_path(sym.symbol.file_id),
        indexer.config().project.root));
    ctx["line"] = sym.symbol.line;
    // Incoming-reference count, matching search's per-hit `callers` field —
    // chokepoint questions answerable without a follow-up call-hierarchy
    // request. Excludes the definition's own self-reference (see
    // Snapshot::caller_count): an uncalled symbol reports 0, not 1.
    if (int callers = snap.caller_count(sym.id); callers != 0) {
        ctx["callers"] = callers;
    }
    // Also without `callers`: its absence says 0 uses, and those may have gone
    // to another declaration.
    levels.shared_name(ctx, sym);
    ctx["symbol_type"] = std::string(to_string(sym.symbol.type));
    ctx["symbol_name"] = sym.symbol.name;
    ElementLevels::declaration(ctx, sym);
    ctx["is_exported"] = sym.is_exported;
    const std::string& definition =
        sym.signature.empty() ? sym.symbol.name : sym.signature;
    ctx["definition"] = definition;
    ctx["context"] = nlohmann::json::array({definition});
    // Go getPurityInfo: function/method symbols carry a purity block when a
    // side-effect analyzer is wired; otherwise the field is omitted.
    attach_purity(ctx, sym, indexer, analyzer);
    attach_source_excerpt(ctx, sym, indexer);
    return ctx;
}

// Resolves a single comma-separated object ID into `contexts` and `targets`,
// or records a descriptive entry in `errors`: an unresolvable id is never
// dropped.
void resolve_object_id(std::string_view id, MasterIndex& indexer,
                       const ReferenceTracker::Snapshot& snap,
                       ElementLevels& levels,
                       nlohmann::json& contexts, nlohmann::json& errors,
                       std::vector<ReferenceTracker::Snapshot::SymbolHandle>&
                           targets,
                       const SideEffectAnalyzer* analyzer) {
    auto decoded = decode_symbol_id(id);
    if (!decoded.has_value()) {
        errors.push_back({{"object_id", std::string(id)},
                          {"error", "invalid object ID: " + std::string(id)}});
        return;
    }
    auto sym = snap.get_enhanced_symbol(*decoded);
    if (sym == nullptr) {
        errors.push_back(
            {{"object_id", std::string(id)},
             {"error", "symbol not found: object_id=" + std::string(id) +
                           " (symbol may have been deleted or index is stale)"}});
        return;
    }

    nlohmann::json ctx =
        build_object_context(*sym, indexer, snap, levels, analyzer);
    // As the caller spelled it.
    ctx["object_id"] = std::string(id);
    contexts.push_back(std::move(ctx));
    targets.push_back(std::move(sym));
}

ToolResult handle_get_context(const nlohmann::json& params,
                              MasterIndex& indexer,
                              const SideEffectAnalyzer* analyzer,
                              GraphPropagator* propagator,
                              SemanticAnnotator* sem_annotator) {
    // Step 0: Alias normalization. `symbol_id`, `object_id`, `object_ids`,
    // `oid` all map to `id`. Go parity (handlers.go:2075 NormalizeContextParams).
    nlohmann::json p = params;
    normalize_context_params(p);

    auto object_id = p.value("id", "");
    auto name = p.value("name", "");
    auto symbol_param = p.value("symbol", "");
    auto path_param = p.value("path", "");
    auto mode = p.value("mode", "");

    // Auto-search shape (symbol + path, no id) — fail-fast with a clear
    // hint. Karpathy #6: no silent empty stub. Tracked as loop-fix.
    if (object_id.empty() && !symbol_param.empty() && !path_param.empty()) {
        return make_json_response(
            autosearch_workflow_hint(symbol_param, path_param));
    }

    // oid= extraction (Go extractObjectIDFromCodeInsight). Lets callers paste
    // code_insight output strings like "see oid=VE,tG" straight in.
    if (!object_id.empty() &&
        object_id.find("oid=") != std::string::npos) {
        auto extracted = extract_oid_prefix(object_id);
        if (!extracted.empty()) {
            std::string joined;
            for (size_t i = 0; i < extracted.size(); ++i) {
                if (i) joined.push_back(',');
                joined.append(extracted[i]);
            }
            object_id = std::move(joined);
            p["id"] = object_id;
        }
    }

    // Apply mode-specific defaults (depth, sections, etc.) before reading
    // params downstream. mode="full" sets max_depth=5 when unset.
    if (std::string error = apply_context_lookup_mode(p); !error.empty()) {
        return make_error_response("get_context", error);
    }

    // Go validateGetContextParams (internal/mcp/handlers.go): exactly one of
    // 'id' or 'name' must be supplied. Fail fast — no silent empty result.
    const bool has_id = !object_id.empty();
    const bool has_name = !name.empty();
    if (!has_id && !has_name) {
        return make_error_response(
            "get_context",
            "missing required 'id' parameter. Use the object ID (o=XX) from "
            "search results, e.g. {\"id\": \"VE\"} or {\"id\": \"VE,tG\"}");
    }
    if (has_id && has_name) {
        return make_error_response(
            "get_context",
            "parameter conflict: use either 'id' OR 'name', not both. "
            "Prefer 'id' with object IDs from search results");
    }
    // A threshold is a probability; set_confidence_threshold drops anything
    // else, which ran a caller's `30` (a percentage) at the default 0.3.
    if (p.contains("confidence_threshold")) {
        const auto& t = p["confidence_threshold"];
        if (!t.is_number() || t.get<double>() < 0.0 || t.get<double>() > 1.0) {
            return make_error_response(
                "get_context",
                "confidence_threshold must be a number in [0, 1], got " +
                    t.dump());
        }
    }

    // Section selection: include_sections / exclude_sections (mode presets
    // write include_sections). An unknown section name is a caller mistake
    // and fails fast with the valid names.
    ContextSections sections = ContextSections::all();
    {
        auto read_names = [](const nlohmann::json* list) {
            std::vector<std::string> names;
            if (list != nullptr && list->is_array()) {
                for (const auto& v : *list) {
                    if (v.is_string()) names.push_back(v.get<std::string>());
                }
            }
            return names;
        };
        std::string err = ContextLookupEngine::parse_sections(
            read_names(p.contains("include_sections") ? &p["include_sections"]
                                                      : nullptr),
            read_names(p.contains("exclude_sections") ? &p["exclude_sections"]
                                                      : nullptr),
            sections);
        if (!err.empty()) return make_error_response("get_context", err);
    }

    const bool include_call_hierarchy =
        p.value("include_call_hierarchy", false);
    const int max_depth = std::clamp(p.value("max_depth", 1), 1, 10);
    int call_tree_nodes = kMaxCallTreeNodes;
    const bool want_hierarchy = include_call_hierarchy && wants_call_hierarchy(p);

    // A name resolves to every symbol that has it, with or without `mode`.
    if (has_name) {
        nlohmann::json contexts = nlohmann::json::array();
        // One pin for the whole request: the symbol handles below, the call
        // hierarchy and the rich context read the same generation.
        auto rt_snap = indexer.ref_tracker().pin();
        auto matches = rt_snap->find_symbols_by_name(name);
        contexts.get_ref<nlohmann::json::array_t&>().reserve(matches.size());
        ElementLevels levels(indexer, *rt_snap);
        for (const auto& sym : matches) {
            if (sym == nullptr) continue;

            nlohmann::json ctx =
                build_object_context(*sym, indexer, *rt_snap, levels, analyzer);

            if (want_hierarchy) {
                attach_call_hierarchy(ctx, *sym, levels, *rt_snap, max_depth,
                                      call_tree_nodes);
            }

            contexts.push_back(std::move(ctx));
        }

        nlohmann::json response;
        response["count"] = static_cast<int>(contexts.size());
        response["contexts"] = std::move(contexts);

        for (const auto& sym : matches) {
            if (sym != nullptr) {
                attach_rich_context(response, *sym, p, sections, rt_snap,
                                    indexer, propagator, sem_annotator);
                break;
            }
        }
        // Empty lookup fails loud (Karpathy #6): hint + fuzzy near-miss
        // suggestions so a typo'd or misremembered name self-corrects in
        // one round trip instead of a bare {contexts:[],count:0}.
        if (response["count"].get<int>() == 0) {
            response["hint"] =
                "no symbol named '" + name + "' in the index. Check "
                "similar_symbols below, or use search to locate it.";
            auto sims = similar_symbol_suggestions(*rt_snap, name);
            if (!sims.empty()) response["similar_symbols"] = std::move(sims);
        }
        return make_json_response(response);
    }

    // Id path: the ids are comma-separated; every option applies as it does
    // to a name.
    nlohmann::json contexts = nlohmann::json::array();
    nlohmann::json errors = nlohmann::json::array();
    auto rt_snap = indexer.ref_tracker().pin();
    ElementLevels levels(indexer, *rt_snap);
    std::vector<ReferenceTracker::Snapshot::SymbolHandle> targets;
    std::string_view remaining = object_id;
    while (!remaining.empty()) {
        auto comma = remaining.find(',');
        std::string_view id = comma == std::string_view::npos
                                  ? remaining
                                  : remaining.substr(0, comma);
        remaining = comma == std::string_view::npos
                        ? std::string_view{}
                        : remaining.substr(comma + 1);
        // Trim surrounding whitespace (Go strings.TrimSpace per id).
        while (!id.empty() && std::isspace(static_cast<unsigned char>(id.front())))
            id.remove_prefix(1);
        while (!id.empty() && std::isspace(static_cast<unsigned char>(id.back())))
            id.remove_suffix(1);
        if (id.empty()) continue;
        resolve_object_id(id, indexer, *rt_snap, levels, contexts, errors,
                          targets, analyzer);
    }
    if (want_hierarchy) {
        if (targets.size() > kMaxHierarchyIds) {
            return make_error_response(
                "get_context",
                "include_call_hierarchy takes at most " +
                    std::to_string(kMaxHierarchyIds) + " ids, got " +
                    std::to_string(targets.size()));
        }
        for (size_t i = 0; i < targets.size(); ++i) {
            attach_call_hierarchy(contexts[i], *targets[i], levels, *rt_snap,
                                  max_depth, call_tree_nodes);
        }
    }

    nlohmann::json response;
    response["count"] = static_cast<int>(contexts.size());
    response["contexts"] = std::move(contexts);
    // Go reports per-id lookup failures in a `errors` array — never dropped.
    if (!errors.empty()) {
        response["errors"] = std::move(errors);
    }
    if (!targets.empty()) {
        attach_rich_context(response, *targets.front(), p, sections, rt_snap,
                            indexer, propagator, sem_annotator);
    }
    return make_json_response(response);
}


}  // namespace mcp
}  // namespace lci
