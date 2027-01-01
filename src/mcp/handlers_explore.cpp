#include <lci/mcp/handlers_explore.h>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <lci/core/callers_report.h>
#include <lci/core/element_levels.h>
#include <lci/search/element_search.h>
#include <lci/core/file_outline.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/symbol_filter.h>
#include <lci/core/symbol_source.h>
#include <lci/git/name_check.h>
#include <lci/idcodec.h>
#include <lci/pagination.h>
#include <lci/indexing/master_index.h>
#include <lci/language_map.h>
#include <lci/mcp/handlers_core.h>  // similar_symbol_suggestions
#include <lci/mcp/handlers_core_shared.h>
#include <lci/mcp/validation.h>
#include <lci/search/search_engine.h>  // relative_to_root
#include <lci/symbol.h>

namespace lci {
namespace mcp {

// -- Helpers ------------------------------------------------------------------

namespace {
// Upper bound of browse_file's max. Above the symbol count of real files, so
// that the max named by more_hint is always accepted.
constexpr int kMaxOutline = 100000;


/// Splits a comma-separated string into trimmed tokens.
std::vector<std::string> parse_list(const std::string& s) {
    std::vector<std::string> result;
    size_t start = 0;
    while (start < s.size()) {
        auto end = s.find(',', start);
        if (end == std::string::npos) end = s.size();
        auto first = s.find_first_not_of(' ', start);
        if (first != std::string::npos && first < end) {
            auto last = s.find_last_not_of(' ', end - 1);
            result.push_back(s.substr(first, last - first + 1));
        }
        start = end + 1;
    }
    return result;
}

/// Returns true if the comma-separated list contains the item.
bool list_contains(const std::string& list, const std::string& item) {
    for (const auto& tok : parse_list(list)) {
        if (tok == item) return true;
    }
    return false;
}

/// Classifies programming language from file extension via the central
/// ext->language table (lci::language_map). Unknown/extensionless paths
/// report "" (empty), matching the pre-centralization contract callers rely
/// on to omit the language field.
std::string language_from_path(const std::string& path) {
    auto info = language_info_for_path(path);
    if (info.language == LangId::Unknown) return "";
    return std::string(to_string(info.language));
}

struct SymbolWithFile {
    const EnhancedSymbol* sym;
    // View into the per-file interned path held by the collect loop; rows
    // must not own a std::string each (that copy was one malloc+free per
    // symbol per list_symbols call — see handle_list_symbols).
    std::string_view file_path;
};

/// list_symbols filter set, read from the request once: the predicate below
/// runs over every indexed symbol and must not allocate (karpathy #2).
struct ListFilters {
    SymbolFilter symbol;
    std::vector<std::string> flags_lower;  // pre-lowered tokens
};

ListFilters make_list_filters(const nlohmann::json& params,
                              const std::string& kind_str,
                              std::string& error) {
    ListFilters f;
    f.symbol.kinds = parse_symbol_kinds(kind_str, error);
    if (params.contains("exported")) {
        f.symbol.exported = params["exported"].get<bool>();
    }
    f.symbol.name = params.value("name", "");
    f.symbol.receiver = params.value("receiver", "");
    if (params.contains("min_complexity")) {
        f.symbol.min_complexity = params["min_complexity"].get<int>();
    }
    if (params.contains("max_complexity")) {
        f.symbol.max_complexity = params["max_complexity"].get<int>();
    }
    if (params.contains("min_params")) {
        f.symbol.min_params = params["min_params"].get<int>();
    }
    if (params.contains("max_params")) {
        f.symbol.max_params = params["max_params"].get<int>();
    }
    for (auto& flag : parse_list(params.value("flags", ""))) {
        f.flags_lower.push_back(to_lower(flag));
    }
    return f;
}

/// Returns true if the symbol matches the pre-parsed filter set.
bool matches_list_filters(const EnhancedSymbol& sym,
                          const ListFilters& f) {
    // Anonymous symbols (empty name) are unaddressable closures/lambdas — they
    // can't be inspected or referenced by name, so they're noise in the "ls for
    // code". Under the default name sort they'd also sort first ("" precedes
    // every name), burying the real symbols. Drop them outright.
    if (sym.symbol.name.empty()) return false;

    if (!f.symbol.matches(sym)) return false;

    for (const auto& low : f.flags_lower) {
        if (low == "async" && !sym.is_async_func()) return false;
        if (low == "variadic" && !sym.is_variadic_func()) return false;
        if (low == "generator" && !sym.is_generator_func()) return false;
        if (low == "method" && !sym.is_method_func()) return false;
    }

    return true;
}

/// Sorts symbol list by the given key.
/// Every key ends in the same tiebreak, which is a total order: file path,
/// line, column, then symbol id. Input file iteration comes from a hash-keyed
/// structure whose order is not stable across runs, and std::sort leaves
/// equal elements in any order (Karpathy rule 4: determinism non-negotiable).
/// The id values can differ from run to run, but one file's ids are handed out
/// in extraction order, so within a file they compare the same on every run.
void sort_symbols(std::vector<SymbolWithFile>& symbols,
                  const std::string& sort_by) {
    auto tiebreak = [](const SymbolWithFile& a, const SymbolWithFile& b) {
        if (a.file_path != b.file_path) return a.file_path < b.file_path;
        if (a.sym->symbol.line != b.sym->symbol.line)
            return a.sym->symbol.line < b.sym->symbol.line;
        if (a.sym->symbol.column != b.sym->symbol.column)
            return a.sym->symbol.column < b.sym->symbol.column;
        return a.sym->id < b.sym->id;
    };
    auto low = to_lower(sort_by);
    if (low == "complexity") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const SymbolWithFile& a, const SymbolWithFile& b) {
                      if (a.sym->complexity != b.sym->complexity)
                          return a.sym->complexity > b.sym->complexity;
                      return tiebreak(a, b);
                  });
    } else if (low == "refs") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const SymbolWithFile& a, const SymbolWithFile& b) {
                      auto ar = a.sym->incoming_ref_count;
                      auto br = b.sym->incoming_ref_count;
                      if (ar != br) return ar > br;
                      return tiebreak(a, b);
                  });
    } else if (low == "line") {
        std::sort(symbols.begin(), symbols.end(), tiebreak);
    } else if (low == "params") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const SymbolWithFile& a, const SymbolWithFile& b) {
                      if (a.sym->parameter_count != b.sym->parameter_count)
                          return a.sym->parameter_count >
                                 b.sym->parameter_count;
                      return tiebreak(a, b);
                  });
    } else {
        // Default: sort by name.
        std::sort(symbols.begin(), symbols.end(),
                  [&](const SymbolWithFile& a, const SymbolWithFile& b) {
                      if (a.sym->symbol.name != b.sym->symbol.name)
                          return a.sym->symbol.name < b.sym->symbol.name;
                      return tiebreak(a, b);
                  });
    }
}

void attach_what_has_no_symbol(nlohmann::json& response,
                               const MasterIndex& indexer, FileID file_id) {
    const FileGaps gaps = find_file_gaps(indexer, file_id);
    add_file_gaps(response, gaps);
    if (!gaps.symbols_unknown.empty()) {
        response["symbols_unknown_hint"] =
            "this file was indexed as text only, so its symbols are not "
            "known; search it or read it.";
    }
    if (gaps.declarations_without_body > 0) {
        response["declarations_hint"] =
            "declarations without a body have no symbol and are not listed; "
            "read the file for them.";
    }
    if (gaps.unread_parts > 0) {
        response["unread_parts_hint"] =
            "the parser could not read these parts of the file (often a "
            "declaration cut by #if); symbols in or around them can be "
            "missing. Read the file from first_unread_line.";
    }
}

}  // namespace

// -- handle_list_symbols ------------------------------------------------------

ToolResult handle_list_symbols(const nlohmann::json& params,
                               MasterIndex& indexer) {
    // kind defaults to "all" — benchmark traces showed agents calling with
    // just a file filter and bouncing off a required-param error.
    auto kind_str = params.value("kind", "all");
    if (kind_str.empty()) kind_str = "all";

    auto rt_snap = indexer.ref_tracker().pin();
    std::string kind_error;
    const auto asked = asked_levels(params.value("levels", ""),
                                    params.value("include", ""), kind_error);
    if (!asked) return make_error_response("list_symbols", kind_error);
    const ListFilters filters =
        make_list_filters(params, kind_str, kind_error);
    if (!kind_error.empty())
        return make_error_response("list_symbols", kind_error);

    const auto page = normalize_page(params);
    const int max_results = page.max;
    const int offset = page.offset;

    auto file_filter = params.value("file", "");
    auto sort_by = params.value("sort", "name");

    // Collect matching symbols. Paths are emitted root-relative; the glob
    // filter accepts both forms (agents paste either).
    //
    // The root-relative path is interned ONCE per file (path_store) and each
    // row carries a std::string_view into it. The previous shape copied the
    // `rel` std::string into every SymbolWithFile row — one malloc+free per
    // indexed symbol per call (the alloc test measured +1 alloc/symbol). With
    // one pass over the symbol table the only per-symbol work left is the
    // allocation-free predicate and a 16-byte view push_back. (karpathy #2.)
    const std::string& proj_root = indexer.config().project.root;
    auto file_ids = indexer.get_all_file_ids();
    std::vector<SymbolWithFile> all_symbols;
    std::vector<std::string> path_store;
    path_store.reserve(file_ids.size());
    FileID only_file{0};  // The file asked for, when the filter names one.

    for (auto fid : file_ids) {
        auto file_path = indexer.get_file_path(fid);
        if (file_path.empty()) continue;
        std::string rel(relative_to_root(file_path, proj_root));

        if (!file_filter.empty() &&
            !path_matches_glob(file_path, file_filter) &&
            !path_matches_glob(rel, file_filter)) {
            continue;
        }
        if (!file_filter.empty()) only_file = path_store.empty() ? fid : FileID{0};

        path_store.push_back(std::move(rel));
        const std::string_view rel_view = path_store.back();

        auto symbols = rt_snap->get_file_enhanced_symbols(fid);
        for (const auto& sym : symbols) {
            if (sym && matches_list_filters(*sym, filters)) {
                all_symbols.push_back({sym.get(), rel_view});
            }
        }
    }

    int total = static_cast<int>(all_symbols.size());

    sort_symbols(all_symbols, sort_by);

    // Apply offset/limit
    if (offset > 0 && offset < total) {
        all_symbols.erase(all_symbols.begin(),
                          all_symbols.begin() + offset);
    } else if (offset >= total) {
        all_symbols.clear();
    }
    if (static_cast<int>(all_symbols.size()) > max_results) {
        all_symbols.resize(static_cast<size_t>(max_results));
    }

    // Build response
    nlohmann::json symbols_json = nlohmann::json::array();
    symbols_json.get_ref<nlohmann::json::array_t&>().reserve(all_symbols.size());
    ElementLevels levels(indexer, *rt_snap);
    for (const auto& swf : all_symbols) {
        nlohmann::json row;
        levels.write(row, *swf.sym, swf.file_path, *asked,
                     ElementLevels::Detail::Row);
        symbols_json.push_back(std::move(row));
    }

    nlohmann::json response;
    response["symbols"] = std::move(symbols_json);
    levels.write_costs(response);
    response["total"] = total;
    response["showing"] = static_cast<int>(all_symbols.size());
    response["has_more"] =
        page_has_more(total, offset, static_cast<int>(all_symbols.size()));
    if (only_file != FileID{0}) {
        attach_what_has_no_symbol(response, indexer, only_file);
    }

    return make_json_response(response);
}

// -- handle_inspect_symbol ----------------------------------------------------

ToolResult handle_inspect_symbol(const nlohmann::json& params,
                                 MasterIndex& indexer) {
    auto name = params.value("name", "");
    auto id_str = params.value("id", "");

    if (name.empty() && id_str.empty()) {
        return make_error_response(
            "inspect_symbol",
            "either 'name' or 'id' parameter is required");
    }

    auto rt_snap = indexer.ref_tracker().pin();
    ElementLevels levels(indexer, *rt_snap);
    std::string level_error;
    const auto asked = asked_levels(params.value("levels", ""),
                                    params.value("include", ""), level_error);
    if (!asked) return make_error_response("inspect_symbol", level_error);

    std::vector<ReferenceTracker::Snapshot::SymbolHandle> matched;

    // Lookup by ID
    if (!id_str.empty()) {
        for (const auto& token : parse_list(id_str)) {
            auto decoded = decode_symbol_id(token);
            if (decoded.has_value()) {
                auto sym = rt_snap->get_enhanced_symbol(decoded.value());
                if (sym) matched.push_back(sym);
            }
        }
    }

    // Lookup by name (fallback)
    if (!name.empty() && matched.empty()) {
        matched = rt_snap->find_symbols_by_name(name);
    }

    // Apply file/type disambiguation
    auto file_filter = params.value("file", "");
    auto type_filter = params.value("type", "");
    if (!file_filter.empty() || !type_filter.empty()) {
        std::string kind_error;
        const auto type_kinds = parse_symbol_kinds(type_filter, kind_error);
        if (!kind_error.empty())
            return make_error_response("inspect_symbol", kind_error);
        std::vector<ReferenceTracker::Snapshot::SymbolHandle> filtered;
        for (const auto& sym : matched) {
            if (!file_filter.empty()) {
                auto fp = indexer.get_file_path(sym->symbol.file_id);
                if (!path_matches_glob(fp, file_filter) &&
                    !path_matches_glob(
                        relative_to_root(fp,
                                         indexer.config().project.root),
                        file_filter)) {
                    continue;
                }
            }
            if (!type_kinds.empty() &&
                !kind_matches(sym->symbol.type, type_kinds)) {
                continue;
            }
            filtered.push_back(sym);
        }
        matched = std::move(filtered);
    }

    // Build results (root-relative paths, matching search output)
    nlohmann::json symbols_json = nlohmann::json::array();
    symbols_json.get_ref<nlohmann::json::array_t&>().reserve(matched.size());
    for (const auto& sym : matched) {
        auto fp = indexer.get_file_path(sym->symbol.file_id);
        std::string rel(relative_to_root(fp, indexer.config().project.root));
        nlohmann::json row;
        levels.write(row, *sym, rel, *asked, ElementLevels::Detail::Full);
        symbols_json.push_back(std::move(row));
    }

    nlohmann::json response;
    response["symbols"] = std::move(symbols_json);
    response["count"] = static_cast<int>(matched.size());
    levels.write_costs(response);

    // Empty lookup fails loud: hint + fuzzy near-miss suggestions (typo'd
    // names self-correct in one round trip; bare {count:0} teaches nothing).
    if (matched.empty()) {
        response["hint"] = name.empty()
                               ? "no symbol resolved from id '" + id_str + "'"
                               : "no symbol named '" + name +
                                     "' in the index. Check similar_symbols "
                                     "below, or use search to locate it.";
        if (!name.empty()) {
            auto sims = similar_symbol_suggestions(*rt_snap, name);
            if (!sims.empty()) response["similar_symbols"] = std::move(sims);
        }
    }

    return make_json_response(response);
}

// -- handle_show --------------------------------------------------------------

ToolResult handle_show(const nlohmann::json& params, MasterIndex& indexer) {
    const std::string targets = params.value("targets", "");
    const int max_lines = params.value("max_lines", kShowMaxLines);
    if (max_lines < 1) {
        return make_error_response("show", "'max_lines' must be 1 or more");
    }
    if (const std::string list = params.value("levels", ""); !list.empty()) {
        std::string error;
        const auto asked = parse_levels(list, error);
        if (!asked) return make_error_response("show", error);
        const auto found = levels_of(indexer, {targets}, *asked, max_lines);
        if (found.at("symbols").empty() && found.at("not_found").empty()) {
            return make_error_response("show",
                                       "'targets' parameter is required");
        }
        return {dump_json_lossy(found), found.at("symbols").empty()};
    }
    ShownSource shown = show_source(indexer, {targets}, max_lines);
    if (shown.asked == 0) {
        return make_error_response("show", "'targets' parameter is required");
    }
    return {std::move(shown.text), shown.not_found.size() == shown.asked};
}

// -- handle_dict --------------------------------------------------------------

ToolResult handle_dict(const nlohmann::json& params, MasterIndex& indexer) {
    const std::string word = params.value("word", "");
    git::SymbolInfo named;
    named.name = params.value("name", "");
    if (word.empty() == named.name.empty()) {
        return make_error_response(
            "dict", "one of the parameters 'word' and 'name' is required");
    }
    std::string error;
    const auto levels = asked_levels(params.value("levels", ""), "", error);
    if (!levels) return make_error_response("dict", error);
    SearchOptions options;
    options.path_scope = params.value("path", "");
    const int limit = clamp_int(params.value("max", kElementsShown), 0, 100);
    if (!word.empty()) {
        return make_json_response(
            dictionary_answer(indexer, word, options, *levels, limit));
    }
    named.type = params.value("kind", "");
    named.file_path = params.value("file", "");
    return make_json_response(
        git::name_answer(indexer, named, *levels, limit));
}

// -- handle_callers -----------------------------------------------------------

ToolResult handle_callers(const nlohmann::json& params, MasterIndex& indexer) {
    auto name = params.value("name", "");
    if (name.empty()) {
        return make_error_response("callers", "'name' parameter is required");
    }
    int max_callers = clamp_int(params.value("max", 50), 1, 1000);

    auto rt_snap = indexer.ref_tracker().pin();
    const std::string& root = indexer.config().project.root;
    auto path_of = [&](FileID fid) {
        return std::string(
            relative_to_root(indexer.get_file_path(fid), root));
    };
    auto report = build_callers_report(*rt_snap, name, max_callers, path_of);
    const auto held =
        indexer.count_lines_with_name(std::string(last_name(name)));
    add_lines_with_name(report, held.count, held.more);

    // Empty lookup fails loud: hint + fuzzy near-miss suggestions.
    if (report["definitions"].empty() && !report.contains("dynamic_count") &&
        !report.contains("unresolved_count")) {
        report["hint"] = "no callable definition of '" + name +
                         "' in the index. Check similar_symbols below, or "
                         "use search to locate it.";
        auto sims = similar_symbol_suggestions(*rt_snap, name);
        if (!sims.empty()) report["similar_symbols"] = std::move(sims);
    }
    return make_json_response(report);
}

// -- handle_browse_file -------------------------------------------------------

ToolResult handle_browse_file(const nlohmann::json& params,
                              MasterIndex& indexer) {
    // `path` is an accepted alias for `file` — search emits root-relative
    // paths agents paste across tools, and search itself scopes with path=.
    auto file_pattern = params.value("file", "");
    if (file_pattern.empty()) file_pattern = params.value("path", "");
    int file_id_param = params.value("file_id", 0);

    if (file_pattern.empty() && file_id_param == 0) {
        return make_error_response(
            "browse_file",
            "either 'file' or 'file_id' parameter is required");
    }

    auto rt_snap = indexer.ref_tracker().pin();

    // Find the target file
    FileID target_fid = 0;
    std::string target_path;
    bool found = false;
    std::vector<std::string> ambiguous_paths;
    size_t ambiguous_total = 0;

    if (file_id_param > 0) {
        target_fid = static_cast<FileID>(file_id_param);
        target_path = indexer.get_file_path(target_fid);
        if (!target_path.empty()) found = true;
    }

    if (!found && !file_pattern.empty()) {
        // The index holds every path with '/', on Windows too.
        std::replace(file_pattern.begin(), file_pattern.end(), '\\', '/');
        if (auto choice = find_indexed_file(indexer, file_pattern,
                                            /*wildcards=*/true)) {
            target_fid = choice->id;
            target_path = std::move(choice->path);
            found = true;
            ambiguous_total = choice->ambiguous_total;
            for (const std::string& path : choice->ambiguous) {
                ambiguous_paths.emplace_back(
                    relative_to_root(path, indexer.config().project.root));
            }
        }
    }

    if (!found) {
        // A definitive lookup miss, not a tool error (matches the
        // inspect_symbol not-found shape): success with found=false + hint.
        nlohmann::json miss;
        miss["operation"] = "browse_file";
        miss["found"] = false;
        miss["reason"] =
            why_not_indexed(indexer.config().project.root, file_pattern);
        miss["hint"] =
            "Use find_files to locate the correct path, or provide "
            "file_id from search results";
        return {dump_json_lossy(miss), false};
    }

    std::string level_error;
    const auto asked = asked_levels(params.value("levels", ""),
                                    params.value("include", ""), level_error);
    if (!asked) return make_error_response("browse_file", level_error);
    int max_results = clamp_int(params.value("max", 100), 1, kMaxOutline);
    const std::string sort_by = params.value("sort", "line");

    // Get symbols for the file
    auto symbols = rt_snap->get_file_enhanced_symbols(target_fid);
    FileOutlineQuery query;
    std::string kind_error;
    query.kinds = parse_symbol_kinds(params.value("kind", ""), kind_error);
    if (!kind_error.empty())
        return make_error_response("browse_file", kind_error);
    if (params.contains("exported")) {
        query.exported = params["exported"].get<bool>();
    }
    query.include_locals = params.value("locals", false);
    query.sort = sort_by;
    FileOutline outline = build_file_outline(symbols, query);
    auto& filtered = outline.symbols;
    const int total = static_cast<int>(filtered.size());

    if (static_cast<int>(filtered.size()) > max_results) {
        filtered.resize(static_cast<size_t>(max_results));
    }

    // Build response. The file is named ONCE in the header (root-relative);
    // per-symbol rows omit it.
    nlohmann::json symbols_json = nlohmann::json::array();
    symbols_json.get_ref<nlohmann::json::array_t&>().reserve(filtered.size());
    ElementLevels levels(indexer, *rt_snap);
    for (const auto& sym : filtered) {
        nlohmann::json row;
        levels.write(row, *sym, {}, *asked, ElementLevels::Detail::Row);
        symbols_json.push_back(std::move(row));
    }

    nlohmann::json response;
    response["file"]["path"] = std::string(relative_to_root(
        target_path, indexer.config().project.root));
    response["file"]["file_id"] = static_cast<int>(target_fid);
    response["file"]["language"] = language_from_path(target_path);
    if (!ambiguous_paths.empty()) {
        response["ambiguous"] = std::move(ambiguous_paths);
        response["ambiguous_total"] = ambiguous_total;
        response["ambiguous_hint"] =
            "multiple files match; the lexicographically smallest "
            "root-relative path was chosen — pass a longer path prefix or "
            "file_id to pick another";
    }
    const int showing = static_cast<int>(symbols_json.size());
    response["symbols"] = std::move(symbols_json);
    levels.write_costs(response);
    response["total"] = total;
    response["showing"] = showing;
    response["has_more"] = showing < total;
    if (showing < total) {
        response["more_hint"] =
            std::to_string(total - showing) + " of " + std::to_string(total) +
            " symbols are not shown. Repeat the call with max=" +
            std::to_string(total) + " for all of them.";
    }
    attach_what_has_no_symbol(response, indexer, target_fid);
    if (outline.locals_left_out > 0) {
        response["locals_left_out"] = outline.locals_left_out;
        response["locals_hint"] =
            "variables and parameters inside functions are left out; "
            "locals=true lists them.";
    }
    if (total > 0) {
        response["hint"] =
            "This outline is extracted from source. For symbol names, types, "
            "signatures, and line numbers, answer from this response; read "
            "the file only if you need code body lines.";
    }

    // Optional stats
    if (params.value("show_stats", false)) {
        const FileOutlineStats counts = file_outline_stats(symbols);
        nlohmann::json stats;
        stats["symbol_count"] = counts.symbols;
        stats["function_count"] = counts.functions;
        stats["type_count"] = counts.types;
        stats["exported_count"] = counts.exported;
        stats["max_complexity"] = counts.max_complexity;
        if (counts.avg_complexity) {
            stats["avg_complexity"] = *counts.avg_complexity;
        }
        response["stats"] = std::move(stats);
    }

    return make_json_response(response);
}

// -- register_explore_handlers ------------------------------------------------

void register_explore_handlers(McpServer& server, MasterIndex* indexer) {
    server.add_tool(
        {"list_symbols",
         "📋 Enumerate and filter symbols in the index. Like 'ls' for "
         "code: list all functions, types, methods with filtering by kind, "
         "file, complexity, params, exported status, and more. Use to "
         "discover what's in the codebase without searching. Returned "
         "signatures, files, line numbers, ids, and refs are source evidence; "
         "do not read files just to confirm them. See 'info list_symbols'.",
         {{"kind", "string",
           "REQUIRED: Symbol kinds (comma-separated): func, type, struct, "
           "interface, method, class, enum, variable, constant, all. "
           "Aliases: fn, var, const, cls, iface",
           ""},
          {"file", "string",
           "Glob pattern for file path filter (e.g., "
           "'internal/mcp/*.go')",
           ""},
          {"exported", "boolean",
           "true=exported only, false=unexported only, omit=all", ""},
          {"name", "string",
           "Substring filter on symbol name (case-insensitive)", ""},
          {"receiver", "string",
           "Filter methods by receiver type (e.g., 'Server')", ""},
          {"min_complexity", "integer", "Minimum cyclomatic complexity", ""},
          {"max_complexity", "integer", "Maximum cyclomatic complexity", ""},
          {"min_params", "integer", "Minimum parameter count", ""},
          {"max_params", "integer", "Maximum parameter count", ""},
          {"flags", "string",
           "Comma-separated flags: async, variadic, generator, method", ""},
          {"sort", "string",
           "Sort by: name (default), complexity, refs, line, params", ""},
          {"max", "integer", "Max results (default: 50, max: 500)", ""},
          {"offset", "integer", "Pagination offset", ""},
          {"levels", "string",
           "What to say of each symbol, comma-separated: tags, name, "
           "signature, summary, body, parent, related, meta, or all (every "
           "one but body). Default: tags,name,signature. costs in the answer "
           "says how many characters the others would add",
           ""},
          {"include", "string", "Older name of levels", ""}},
         {"kind"}},
        [indexer](const nlohmann::json& p) -> ToolResult {
            if (!indexer) {
                return make_unavailable_response(
                    "list_symbols", "index not available",
                    "retry shortly; the server is still starting or indexing");
            }
            return indexer->read_one_generation(
                [&] { return handle_list_symbols(p, *indexer); });
        },
        // concurrent_ok proof: pins one ReferenceTracker RCU snapshot
        // (tracker.pin()), reads symbol store / file paths / content store
        // through their lock-free snapshot APIs; only const statics.
        /*concurrent_ok=*/true);

    server.add_tool(
        {"inspect_symbol",
         "🔎 Deep inspect a single symbol. Given a name or object IDs, "
         "says as much of it as `levels` asks for, from its tags to its whole "
         "code; costs says how many characters the other levels would add. "
         "Treat this output as the source-backed answer. See 'info "
         "inspect_symbol'.",
         {{"name", "string",
           "Symbol name (exact match; may return multiple if ambiguous)",
           ""},
          {"id", "string",
           "Object IDs from search/list_symbols results, comma-separated",
           ""},
          {"file", "string", "File path pattern to disambiguate", ""},
          {"type", "string",
           "Symbol type to disambiguate (e.g., 'function', 'struct')", ""},
          {"levels", "string",
           "What to say of it, comma-separated: tags, name, signature (with "
           "its types and where they are defined), summary, body (the code), "
           "parent, related (callers, callees, types, tests), meta (size, "
           "complexity, last change), or all (every one but body). Default: "
           "tags,name,signature",
           ""},
          {"include", "string", "Older name of levels", ""}},
         {}},
        [indexer](const nlohmann::json& p) -> ToolResult {
            if (!indexer) {
                return make_unavailable_response(
                    "inspect_symbol", "index not available",
                    "retry shortly; the server is still starting or indexing");
            }
            return indexer->read_one_generation(
                [&] { return handle_inspect_symbol(p, *indexer); });
        },
        // concurrent_ok proof: same shape as list_symbols — tracker.pin()
        // snapshot + const tracker reads (get_caller_names/get_callee_names/
        // get_type_relationships) + snapshot file/content reads; no shared
        // mutable state.
        /*concurrent_ok=*/true);

    server.add_tool(
        {"browse_file",
         "📂 Browse all symbols in a file - the outline view. Shows the "
         "complete symbol table for a specific file with filtering, "
         "sorting, and optional stats. The outline is source-derived; "
         "do not open the file merely to verify symbol names, signatures, or "
         "line numbers already shown. See 'info browse_file'.",
         {{"file", "string",
           "File path (exact, suffix, or glob match)", ""},
          {"path", "string", "Alias for 'file'", ""},
          {"file_id", "integer", "File ID (alternative to path)", ""},
          {"kind", "string",
           "Filter by symbol kinds (same as list_symbols)", ""},
          {"exported", "boolean", "Visibility filter", ""},
          {"sort", "string",
           "Sort by: line (default), name, type, complexity, refs", ""},
          {"max", "integer",
           "Max symbols (default: 100); has_more and more_hint say when "
           "some are left out",
           ""},
          {"locals", "boolean",
           "Include variables and parameters inside functions "
           "(default: false; locals_left_out counts them)",
           ""},
          {"levels", "string",
           "Same as list_symbols. Default: tags,name,signature", ""},
          {"include", "string", "Older name of levels", ""},
          {"show_stats", "boolean",
           "Include file-level statistics (symbol counts, avg complexity)",
           ""}},
         {}},
        [indexer](const nlohmann::json& p) -> ToolResult {
            if (!indexer) {
                return make_unavailable_response(
                    "browse_file", "index not available",
                    "retry shortly; the server is still starting or indexing");
            }
            return indexer->read_one_generation(
                [&] { return handle_browse_file(p, *indexer); });
        },
        // concurrent_ok proof: tracker.pin() snapshot + snapshot-based file
        // path / content store reads; only const statics.
        /*concurrent_ok=*/true);

    server.add_tool(
        {"show",
         "Read functions by name instead of reading files: the whole code of "
         "each target as plain text under its file and lines, doc comment "
         "included. "
         "Use it in place of sed, cat or a file read when you know a name or "
         "a line. A target over max_lines answers with its head, an outline "
         "of the rest and the target that shows it.",
         {{"targets", "string",
           "REQUIRED: one or more, comma-separated: Name, Type.Name, "
           "path/File.cs:Name, or path/File.cs:120-180 (the functions those "
           "lines touch)",
           ""},
          {"max_lines", "integer",
           "Most lines for one target (default: 200)", ""},
          {"levels", "string",
           "Say these of each target as JSON instead of its code: tags, "
           "name, signature, summary, body, parent, related, meta, all",
           ""}},
         {"targets"}},
        [indexer](const nlohmann::json& p) -> ToolResult {
            if (!indexer) {
                return make_unavailable_response(
                    "show", "index not available",
                    "retry shortly; the server is still starting or indexing");
            }
            return handle_show(p, *indexer);
        },
        // concurrent_ok proof: show_source reads one published generation.
        /*concurrent_ok=*/true);

    server.add_tool(
        {"dict",
         "What this project calls something, before you name or look for it. "
         "Give a word or a few: answers with the term of the project's "
         "glossary, how many names have the word, the words its names use "
         "where its comments say yours, and the functions and types meant, "
         "best first. Give a name you think of using instead: answers with "
         "what is wrong with it here and the elements that may do this "
         "already.",
         {{"word", "string", "One word or several; this or name", ""},
          {"name", "string", "A name to check before you use it", ""},
          {"kind", "string", "What the name is for: function, class, ...", ""},
          {"file", "string", "The file it is for", ""},
          {"levels", "string",
           "What to say of each element: tags, name, signature, summary, "
           "body, parent, related, meta, all (default: tags,name,signature)",
           ""},
          {"path", "string", "Only elements under this folder", ""},
          {"max", "integer", "Most elements (default: 10, max: 100)", ""}},
         {}},
        [indexer](const nlohmann::json& p) -> ToolResult {
            if (!indexer) {
                return make_unavailable_response(
                    "dict", "index not available",
                    "retry shortly; the server is still starting or indexing");
            }
            return handle_dict(p, *indexer);
        },
        // concurrent_ok proof: dictionary_answer reads one published
        // generation; the dictionary itself is made once under its own mutex.
        /*concurrent_ok=*/true);

    server.add_tool(
        {"callers",
         "📞 Who calls this symbol? Resolved call-graph query (not a text "
         "scan): confirmed callers grouped by enclosing function with "
         "call-site lines and counts. Dynamic-dispatch and unresolved call "
         "sites are listed separately, never mixed into confirmed callers.",
         {{"name", "string", "REQUIRED: Symbol name (exact match)", ""},
          {"max", "integer",
           "Max caller groups (default: 50, max: 1000); response sets "
           "truncated=true when the cap is hit",
           ""}},
         {"name"}},
        [indexer](const nlohmann::json& p) -> ToolResult {
            if (!indexer) {
                return make_unavailable_response(
                    "callers", "index not available",
                    "retry shortly; the server is still starting or indexing");
            }
            return handle_callers(p, *indexer);
        },
        // concurrent_ok proof: tracker.pin() snapshot reads only.
        /*concurrent_ok=*/true);
}

}  // namespace mcp
}  // namespace lci
