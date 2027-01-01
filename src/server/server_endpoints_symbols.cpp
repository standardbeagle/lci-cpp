#include <lci/server/server.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <functional>
#include <thread>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include <lci/core/callers_report.h>
#include <lci/core/element_levels.h>
#include <lci/core/file_outline.h>
#include <lci/core/symbol_filter.h>
#include <lci/core/changed_functions.h>
#include <lci/core/symbol_source.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/text.h>
#include <lci/pagination.h>
#include <lci/file_info.h>
#include <lci/git/analyzer.h>
#include <lci/git/name_check.h>
#include <lci/git/provider.h>
#include <lci/idcodec.h>
#include <lci/indexing/master_index.h>
#include <lci/language_map.h>
#include <lci/search/element_search.h>
#include <lci/search/search_engine.h>
#include <lci/search/search_options.h>
#include <lci/server/client.h>
#include <lci/server/request_decode.h>
#include <lci/version.h>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#else
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <fstream>

#include "commit_indexes.h"

namespace lci {


namespace {
// Classifies programming language from file extension via the central
// ext->language table (lci::language_map). Unknown/extensionless paths report
// "" (empty), matching Go's httpLanguageFromPath default and the field-omission
// contract downstream.

/// The `levels` of a request. Without them the endpoints answer with their
/// older fields, which editors read.
std::optional<LevelSet> levels_in(const nlohmann::json& body,
                                  std::string& error) {
    std::string list;
    if (!server_request::optional_string(body, "levels", list, error) ||
        list.empty()) {
        return std::nullopt;
    }
    return parse_levels(list, error);
}

}  // namespace

// -- Endpoint: /list-symbols --------------------------------------------------

void IndexServer::answer_of_one_generation(Handler handler,
                                           const httplib::Request& req,
                                           httplib::Response& res) {
    res = indexer_->read_one_generation([&] {
        httplib::Response answer = res;
        (this->*handler)(req, answer);
        return answer;
    });
}

void IndexServer::handle_list_symbols(const httplib::Request& req,
                                       httplib::Response& res) {
    if (!require_ready(res)) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const nlohmann::json::exception&) {
        error_response(res, 400, "invalid JSON body");
        return;
    }

    std::string kind_str, file_filter, file_glob;
    std::string sort_key;
    SymbolFilter filter;
    int page_max = 0, page_offset = 0;
    std::string decode_error;
    if (!server_request::require_object(body, decode_error) ||
        !server_request::optional_string(body, "kind", kind_str,
                                         decode_error) ||
        !server_request::optional_string(body, "file", file_filter,
                                         decode_error) ||
        !server_request::optional_string(body, "file_glob", file_glob,
                                         decode_error) ||
        !server_request::optional_string(body, "name", filter.name,
                                         decode_error) ||
        !server_request::optional_string(body, "receiver", filter.receiver,
                                         decode_error) ||
        !server_request::optional_string(body, "sort", sort_key,
                                         decode_error) ||
        !server_request::optional_nullable_field(body, "exported",
                                                 filter.exported,
                                                 decode_error) ||
        !server_request::optional_nullable_field(body, "min_complexity",
                                                 filter.min_complexity,
                                                 decode_error) ||
        !server_request::optional_nullable_field(body, "max_complexity",
                                                 filter.max_complexity,
                                                 decode_error) ||
        !server_request::optional_nullable_field(body, "min_params",
                                                 filter.min_params,
                                                 decode_error) ||
        !server_request::optional_nullable_field(body, "max_params",
                                                 filter.max_params,
                                                 decode_error) ||
        // Validated as integers here so normalize_page's value() reads
        // below can never throw a type_error into httplib.
        !server_request::optional_field(body, "max", page_max,
                                        decode_error) ||
        !server_request::optional_field(body, "offset", page_offset,
                                        decode_error)) {
        error_response(res, 400, decode_error);
        return;
    }

    filter.kinds = parse_symbol_kinds(kind_str, decode_error);
    if (!decode_error.empty()) {
        error_response(res, 400, decode_error);
        return;
    }
    const auto levels_asked = levels_in(body, decode_error);
    if (!decode_error.empty()) {
        error_response(res, 400, decode_error);
        return;
    }
    const auto page = normalize_page(body);
    const int max_results = page.max;
    const int offset = page.offset;

    auto all_file_ids = indexer_->get_all_file_ids();
    // Sort by file_id ascending for deterministic output ordering.
    // get_all_file_ids() iterates a hash map and returns ids in arbitrary
    // order; without sorting, list-symbols output is non-reproducible across
    // runs and diverges from the Go reference (which iterates files in
    // insertion / file_id order).
    std::sort(all_file_ids.begin(), all_file_ids.end());

    // Collect ALL matching symbols before paging. The sort (when requested)
    // must run over the full filtered set: sorting a pre-capped page turns
    // "top N by complexity" into "an arbitrary page, reordered" — the same
    // cap-before-score defect class fixed in find_files (1d00e11).
    struct Row {
        ReferenceTracker::Snapshot::SymbolHandle sym;
        uint32_t path_idx;
    };
    std::vector<Row> rows;
    std::vector<std::string> row_paths;  // One entry per contributing file.
    int matched_files = 0;
    FileID only_file{0};  // The file asked for, when the filter names one.

    auto rt_snap = indexer_->ref_tracker().pin();
    for (auto fid : all_file_ids) {
        auto file_path = indexer_->get_file_path(fid);
        if (file_path.empty()) continue;
        if (!file_glob.empty() &&
            !glob_match_path_or_basename(file_glob, file_path)) {
            continue;
        }

        if (!file_filter.empty()) {
            auto base = std::filesystem::path(file_path).filename().string();
            bool matched = (file_path.find(file_filter) != std::string::npos) ||
                           (base.find(file_filter) != std::string::npos);
            if (!matched) continue;
            only_file = matched_files++ == 0 ? fid : FileID{0};
        }

        auto symbols = rt_snap->get_file_enhanced_symbols(fid);
        for (const auto& sym : symbols) {
            if (!filter.matches(*sym)) continue;

            if (rows.empty() || row_paths.back() != file_path) {
                row_paths.push_back(file_path);
            }
            rows.push_back(
                {sym, static_cast<uint32_t>(row_paths.size() - 1)});
        }
    }

    // Server-side sort mirrors the CLI's sym_sort_symbols keys exactly
    // (complexity/refs/params descending, line/name ascending, empty =
    // deterministic file/line collection order). stable_sort over the
    // deterministic collection order keeps ties reproducible across runs.
    if (!sort_key.empty()) {
        auto by = [&](auto key_less) {
            std::stable_sort(rows.begin(), rows.end(), key_less);
        };
        if (sort_key == "complexity") {
            by([](const Row& a, const Row& b) {
                return a.sym->complexity > b.sym->complexity;
            });
        } else if (sort_key == "refs") {
            by([](const Row& a, const Row& b) {
                return a.sym->incoming_ref_count + a.sym->outgoing_ref_count >
                       b.sym->incoming_ref_count + b.sym->outgoing_ref_count;
            });
        } else if (sort_key == "params") {
            by([](const Row& a, const Row& b) {
                return a.sym->parameter_count > b.sym->parameter_count;
            });
        } else if (sort_key == "line") {
            by([&](const Row& a, const Row& b) {
                if (a.path_idx != b.path_idx) {
                    return row_paths[a.path_idx] < row_paths[b.path_idx];
                }
                return a.sym->symbol.line < b.sym->symbol.line;
            });
        } else {
            // Default + unknown -> name (ascending), like the CLI.
            by([](const Row& a, const Row& b) {
                return a.sym->symbol.name < b.sym->symbol.name;
            });
        }
    }

    const int total = static_cast<int>(rows.size());
    nlohmann::json entries = nlohmann::json::array();
    ElementLevels levels(*indexer_, *rt_snap);
    for (int i = offset;
         i < total && static_cast<int>(entries.size()) < max_results; ++i) {
        const auto& sym = rows[static_cast<size_t>(i)].sym;
        const std::string& file_path =
            row_paths[rows[static_cast<size_t>(i)].path_idx];

        // Mirror Go's `json:",omitempty"` semantics: only emit
        // numeric/string fields when non-zero / non-empty so that
        // canonicalised JSON matches the Go reference output.
        // Note: Go's /list-symbols handler intentionally omits the
        // `signature` field (it's exposed only via /inspect-symbol
        // in the Go reference). Match that here so summary listings
        // stay identical and signatures only appear where Go
        // surfaces them.
        nlohmann::json e;
        if (levels_asked) {
            levels.write(e, *sym, file_path, *levels_asked,
                         ElementLevels::Detail::Row);
        } else {
            ElementLevels::row(e, *sym, file_path);
        }
        entries.push_back(e);
    }

    nlohmann::json j;
    j["symbols"] = entries;
    levels.write_costs(j);
    j["total"] = total;
    j["showing"] = static_cast<int>(entries.size());
    j["has_more"] =
        page_has_more(total, offset, static_cast<int>(entries.size()));
    if (only_file != FileID{0}) {
        add_file_gaps(j, find_file_gaps(*indexer_, only_file));
    }
    json_response(res, j);
}

// -- Endpoint: /inspect-symbol ------------------------------------------------

void IndexServer::handle_inspect_symbol(const httplib::Request& req,
                                         httplib::Response& res) {
    if (!require_ready(res)) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const nlohmann::json::exception&) {
        error_response(res, 400, "invalid JSON body");
        return;
    }

    std::string id_str, name_str, file_filter, type_filter, include_raw;
    bool rows = false;
    std::string decode_error;
    if (!server_request::require_object(body, decode_error) ||
        !server_request::optional_string(body, "id", id_str, decode_error) ||
        !server_request::optional_string(body, "name", name_str,
                                         decode_error) ||
        !server_request::optional_string(body, "file", file_filter,
                                         decode_error) ||
        !server_request::optional_string(body, "type", type_filter,
                                         decode_error) ||
        !server_request::optional_string(body, "include", include_raw,
                                         decode_error) ||
        !server_request::optional_field(body, "rows", rows, decode_error)) {
        error_response(res, 400, decode_error);
        return;
    }

    const auto levels_asked = levels_in(body, decode_error);
    if (!decode_error.empty()) {
        error_response(res, 400, decode_error);
        return;
    }
    const auto type_kinds = parse_symbol_kinds(type_filter, decode_error);
    if (!decode_error.empty()) {
        error_response(res, 400, decode_error);
        return;
    }

    std::vector<ReferenceTracker::Snapshot::SymbolHandle> matched;

    // Pin the RCU snapshot for the lifetime of every pointer pulled from the
    // tracker below (matched[] elements and the type-hierarchy lookups all
    // point into this snapshot; it must outlive the serialization loop).
    auto rt_snap = indexer_->ref_tracker().pin();

    // Try by ID first
    if (!id_str.empty()) {
        for (std::string_view list = id_str;;) {
            const size_t comma = list.find(',');
            if (const auto id = decode_symbol_id(list.substr(0, comma))) {
                auto sym = rt_snap->get_enhanced_symbol(*id);
                if (sym != nullptr) matched.push_back(std::move(sym));
            }
            if (comma == std::string_view::npos) break;
            list.remove_prefix(comma + 1);
        }
    }

    // Try by name if no ID match
    if (matched.empty() && !name_str.empty()) {
        matched = rt_snap->find_symbols_by_name(name_str);
    }

    // Apply disambiguators (file, type)
    if (!file_filter.empty() || !type_filter.empty()) {

        std::vector<ReferenceTracker::Snapshot::SymbolHandle> filtered;
        for (const auto& sym : matched) {
            if (!file_filter.empty()) {
                auto fp = indexer_->get_file_path(sym->symbol.file_id);
                auto base = std::filesystem::path(fp).filename().string();
                if (fp.find(file_filter) == std::string::npos &&
                    base.find(file_filter) == std::string::npos) {
                    continue;
                }
            }
            if (!type_kinds.empty() &&
                !kind_matches(sym->symbol.type, type_kinds)) {
                continue;
            }
            filtered.push_back(sym);
        }
        matched = filtered;
    }

    const bool include_signature =
        include_raw == "all" || include_raw == "signature" ||
        include_raw.find("signature") != std::string::npos;

    ElementLevels levels(*indexer_, *rt_snap);
    nlohmann::json symbols = nlohmann::json::array();
    for (const auto& sym : matched) {
        auto fp = indexer_->get_file_path(sym->symbol.file_id);

        nlohmann::json e;
        if (levels_asked) {
            levels.write(e, *sym, fp, *levels_asked,
                         rows ? ElementLevels::Detail::Row
                              : ElementLevels::Detail::Full);
            symbols.push_back(std::move(e));
            continue;
        }
        ElementLevels::name(e, *sym, fp);
        ElementLevels::id(e, *sym);
        // Consumed by the CLI's `--enhanced` / `--assembly` modes to render
        // the surrounding block.
        ElementLevels::extent(e, *sym);
        e["is_exported"] = sym->is_exported;
        e["complexity"] = sym->complexity;
        e["outgoing_refs"] = static_cast<int>(sym->outgoing_ref_count);
        if (include_signature) ElementLevels::signature(e, *sym);
        ElementLevels::doc(e, *sym);
        ElementLevels::parameter_count(e, *sym);
        ElementLevels::receiver(e, *sym);
        if (sym->incoming_ref_count != 0) {
            e["incoming_refs"] = static_cast<int>(sym->incoming_ref_count);
        }
        levels.shared_name(e, *sym);
        levels.lines_with_name(e, *sym);
        levels.unattributed_calls(e, *sym);
        levels.caller_names(e, *sym);
        if (e["callers"].empty()) e.erase("callers");
        levels.callee_names(e, *sym);
        if (e["callees"].empty()) e.erase("callees");
        levels.type_hierarchy(e, *sym, /*empty_lists=*/true);
        ElementLevels::scope_chain(e, *sym);

        // Function flags
        if (sym->function_flags != 0) {
            nlohmann::json flags = nlohmann::json::array();
            if (sym->is_async_func()) flags.push_back("async");
            if (sym->is_generator_func()) flags.push_back("generator");
            if (sym->is_method_func()) flags.push_back("method");
            if (sym->is_variadic_func()) flags.push_back("variadic");
            e["function_flags"] = flags;
        }

        // Variable flags
        if (sym->variable_flags != 0) {
            nlohmann::json flags = nlohmann::json::array();
            if (sym->is_const()) flags.push_back("const");
            if (sym->is_static()) flags.push_back("static");
            if (sym->is_pointer()) flags.push_back("pointer");
            e["variable_flags"] = flags;
        }

        symbols.push_back(e);
    }

    nlohmann::json j;
    j["symbols"] = symbols;
    j["count"] = static_cast<int>(symbols.size());
    levels.write_costs(j);
    json_response(res, j);
}

// -- Endpoint: /dict ----------------------------------------------------------

void IndexServer::handle_dict(const httplib::Request& req,
                              httplib::Response& res) {
    if (!require_ready(res)) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const nlohmann::json::exception&) {
        error_response(res, 400, "invalid JSON body");
        return;
    }

    std::string question;
    git::SymbolInfo named;
    int max_elements = kElementsShown;
    SearchOptions options;
    std::string decode_error;
    if (!server_request::require_object(body, decode_error) ||
        !server_request::optional_string(body, "question", question,
                                         decode_error) ||
        !server_request::optional_string(body, "name", named.name,
                                         decode_error) ||
        !server_request::optional_string(body, "kind", named.type,
                                         decode_error) ||
        !server_request::optional_string(body, "file", named.file_path,
                                         decode_error) ||
        !server_request::optional_field(body, "max_elements", max_elements,
                                        decode_error) ||
        !server_request::optional_string_array(body, "paths",
                                               options.path_scopes,
                                               decode_error)) {
        error_response(res, 400, decode_error);
        return;
    }
    const auto levels = levels_in(body, decode_error);
    if (!decode_error.empty()) {
        error_response(res, 400, decode_error);
        return;
    }
    if (question.empty() == named.name.empty() || max_elements < 0 ||
        max_elements > 100) {
        error_response(res, 400, question.empty() == named.name.empty()
                                     ? "one of question and name is required"
                                     : "max_elements must be 0 to 100");
        return;
    }

    std::string at;
    std::shared_ptr<CommitIndex> commit;
    if (!commit_asked_for(body, at, commit, res)) return;
    const MasterIndex& index = commit ? commit->index : *indexer_;
    const LevelSet asked = levels.value_or(kDefaultLevels);
    nlohmann::json j =
        named.name.empty()
            ? dictionary_answer(index, question, options, asked, max_elements)
            : git::name_answer(index, named, asked, max_elements);
    if (commit) j["commit"] = commit->commit;
    json_response(res, j);
}

// -- Endpoint: /show ----------------------------------------------------------

void IndexServer::handle_show(const httplib::Request& req,
                              httplib::Response& res) {
    if (!require_ready(res)) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const nlohmann::json::exception&) {
        error_response(res, 400, "invalid JSON body");
        return;
    }

    std::vector<std::string> targets;
    int max_lines = kShowMaxLines;
    std::string decode_error;
    if (!server_request::require_object(body, decode_error) ||
        !server_request::optional_string_array(body, "targets", targets,
                                               decode_error) ||
        !server_request::optional_field(body, "max_lines", max_lines,
                                        decode_error)) {
        error_response(res, 400, decode_error);
        return;
    }
    const auto levels_asked = levels_in(body, decode_error);
    if (!decode_error.empty()) {
        error_response(res, 400, decode_error);
        return;
    }
    if (max_lines < 1) {
        error_response(res, 400, "max_lines must be 1 or more");
        return;
    }

    std::string at;
    std::shared_ptr<CommitIndex> commit;
    if (!commit_asked_for(body, at, commit, res)) return;
    if (levels_asked) {
        nlohmann::json j = levels_of(commit ? commit->index : *indexer_,
                                     targets, *levels_asked, max_lines, at);
        if (j.at("symbols").empty() && j.at("not_found").empty()) {
            error_response(res, 400, "targets is required");
            return;
        }
        if (commit) j["commit"] = commit->commit;
        json_response(res, j);
        return;
    }
    ShownSource shown = show_source(commit ? commit->index : *indexer_, targets,
                                    max_lines, at);
    if (shown.asked == 0) {
        error_response(res, 400, "targets is required");
        return;
    }
    nlohmann::json j{{"text", std::move(shown.text)},
                     {"not_found", std::move(shown.not_found)}};
    if (commit) j["commit"] = commit->commit;
    json_response(res, j);
}

// -- Endpoint: /changed -------------------------------------------------------

bool IndexServer::commit_asked_for(const nlohmann::json& body, std::string& at,
                                   std::shared_ptr<CommitIndex>& commit,
                                   httplib::Response& res) {
    std::string error;
    if (!server_request::optional_string(body, "at", at, error)) {
        error_response(res, 400, error);
        return false;
    }
    if (const auto it = body.find("at"); it == body.end() || it->is_null()) {
        return true;
    }
    if (at.empty()) {
        error_response(res, 400, "at names no commit, branch or tag");
        return false;
    }
    commit = commits_->at(at, error);
    if (commit == nullptr) error_response(res, 400, error);
    return commit != nullptr;
}

void IndexServer::handle_changed(const httplib::Request& req,
                                 httplib::Response& res) {
    if (!require_ready(res)) return;

    std::string range;
    std::string error;
    const auto body = nlohmann::json::parse(req.body, nullptr, false);
    if (body.is_discarded()) {
        error_response(res, 400, "invalid JSON body");
        return;
    }
    if (!server_request::require_object(body, error) ||
        !server_request::optional_string(body, "range", range, error)) {
        error_response(res, 400, error);
        return;
    }
    const size_t dots = range.find("..");
    const std::string base = range.substr(0, dots);
    std::string head;
    bool since_fork = false;
    if (dots != std::string::npos) {
        since_fork = range.compare(dots, 3, "...") == 0;
        head = range.substr(dots + (since_fork ? 3 : 2));
        if (head.empty()) head = "HEAD";  // as git reads it
    }
    if (base.empty()) {
        error_response(res, 400,
                       "range is required: base..head, base...head, or base "
                       "alone for what changed since then");
        return;
    }

    const auto before = since_fork ? commits_->at_fork(base, head, error)
                                   : commits_->at(base, error);
    const auto after = before == nullptr || head.empty()
                           ? nullptr
                           : commits_->at(head, error);
    if (before == nullptr || (after == nullptr && !head.empty())) {
        error_response(res, 400, error);
        return;
    }

    const MasterIndex& now = after ? after->index : *indexer_;
    const ChangedFunctions found = now.read_one_generation(
        [&] { return changed_functions(before->index, now); });
    auto functions = nlohmann::json::array();
    for (const ChangedFunction& f : found.functions) {
        const bool added = f.kind == ChangedFunction::Kind::Added;
        const bool removed = f.kind == ChangedFunction::Kind::Removed;
        nlohmann::json row{
            {"change", added ? "added" : removed ? "removed" : "changed"},
            {"file", f.file},
            {"name", f.name},
            {"line", f.line}};
        if (!added) row["lines_before"] = f.lines_before;
        if (!removed) row["lines_after"] = f.lines_after;
        functions.push_back(std::move(row));
    }
    auto not_compared = nlohmann::json::array();
    for (const auto& [file, reason] : found.not_compared) {
        not_compared.push_back({{"file", file}, {"reason", reason}});
    }
    json_response(res, {{"functions", std::move(functions)},
                        {"other_files", found.other_files},
                        {"not_compared", std::move(not_compared)}});
}

// -- Endpoint: /browse-file ---------------------------------------------------

void IndexServer::handle_browse_file(const httplib::Request& req,
                                      httplib::Response& res) {
    if (!require_ready(res)) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const nlohmann::json::exception&) {
        error_response(res, 400, "invalid JSON body");
        return;
    }

    std::optional<int> file_id_raw;
    std::string file_str, kind_str, sort_key, if_content_hash;
    bool include_locals = false;
    std::optional<bool> exported_filter;
    int max_results = 100;
    bool show_imports = false, show_stats = false;
    std::string decode_error;
    if (!server_request::require_object(body, decode_error) ||
        !server_request::optional_nullable_field(body, "file_id",
                                                 file_id_raw, decode_error) ||
        !server_request::optional_string(body, "file", file_str,
                                         decode_error) ||
        !server_request::optional_string(body, "kind", kind_str,
                                         decode_error) ||
        !server_request::optional_nullable_field(body, "exported",
                                                 exported_filter,
                                                 decode_error) ||
        !server_request::optional_field(body, "max", max_results,
                                        decode_error) ||
        !server_request::optional_string(body, "sort", sort_key,
                                         decode_error) ||
        !server_request::optional_string(body, "if_content_hash",
                                         if_content_hash, decode_error) ||
        !server_request::optional_field(body, "locals", include_locals,
                                        decode_error) ||
        !server_request::optional_field(body, "show_imports", show_imports,
                                        decode_error) ||
        !server_request::optional_field(body, "show_stats", show_stats,
                                        decode_error)) {
        error_response(res, 400, decode_error);
        return;
    }

    const auto levels_asked = levels_in(body, decode_error);
    if (!decode_error.empty()) {
        error_response(res, 400, decode_error);
        return;
    }
    FileOutlineQuery query;
    query.kinds = parse_symbol_kinds(kind_str, decode_error);
    if (!decode_error.empty()) {
        error_response(res, 400, decode_error);
        return;
    }

    std::string at;
    std::shared_ptr<CommitIndex> commit;
    if (!commit_asked_for(body, at, commit, res)) return;
    const MasterIndex& index = commit ? commit->index : *indexer_;

    FileID target_fid = 0;
    std::string target_path;
    bool found = false;

    // Try by file_id first
    if (file_id_raw.has_value()) {
        target_fid = static_cast<FileID>(*file_id_raw);
        target_path = index.get_file_path(target_fid);
        if (!target_path.empty()) found = true;
    }

    // Try by file path. An exact path wins; otherwise every path that ends in
    // it is a candidate.
    std::vector<std::string> ambiguous_paths;
    size_t ambiguous_total = 0;
    if (!found && !file_str.empty()) {
        // The index holds every path with '/', on Windows too.
        std::replace(file_str.begin(), file_str.end(), '\\', '/');
        if (auto choice = find_indexed_file(index, file_str,
                                            /*wildcards=*/false)) {
            target_fid = choice->id;
            target_path = std::move(choice->path);
            found = true;
            ambiguous_paths = std::move(choice->ambiguous);
            ambiguous_total = choice->ambiguous_total;
        }
    }

    if (!found) {
        nlohmann::json j;
        j["error"] =
            commit ? not_in_commit(file_str, at)
                   : why_not_indexed(index.config().project.root, file_str);
        json_response(res, j);
        return;
    }

    if (!if_content_hash.empty()) {
        char held[17];
        std::snprintf(held, sizeof(held), "%016llx",
                      static_cast<unsigned long long>(
                          index.file_content_store().get_fast_hash(
                              target_fid)));
        if (if_content_hash != held) {
            json_response(res,
                          {{"error", "the index holds other content of " +
                                         target_path}});
            return;
        }
    }

    if (max_results <= 0) max_results = 100;

    auto rt_snap = index.ref_tracker().pin();
    auto symbols = rt_snap->get_file_enhanced_symbols(target_fid);

    query.exported = exported_filter;
    query.include_locals = include_locals;
    query.sort = sort_key;
    const FileOutline outline = build_file_outline(symbols, query);
    const int total = static_cast<int>(outline.symbols.size());

    nlohmann::json entries = nlohmann::json::array();
    ElementLevels levels(index, *rt_snap);
    for (const EnhancedSymbol* sym : outline.symbols) {
        if (static_cast<int>(entries.size()) >= max_results) break;

        // Same omitempty treatment as /list-symbols so HTTP browse-file
        // shape matches Go's reference encoder field-for-field. Go's
        // /browse-file (like /list-symbols) intentionally omits the
        // `signature` field, surfacing it only through /inspect-symbol.
        nlohmann::json e;
        if (levels_asked) {
            // The file is named once, above them.
            levels.write(e, *sym, {}, *levels_asked,
                         ElementLevels::Detail::Row);
            entries.push_back(std::move(e));
            continue;
        }
        ElementLevels::row(e, *sym, target_path);
        // Lets the CLI's enhanced/assembly output modes find the bounds of the
        // enclosing block here as well as in /inspect-symbol.
        ElementLevels::extent(e, *sym);
        entries.push_back(e);
    }

    nlohmann::json j;
    j["file"]["path"] = target_path;
    j["file"]["file_id"] = static_cast<int>(target_fid);
    j["file"]["language"] = language_from_path(target_path);
    j["symbols"] = entries;
    levels.write_costs(j);
    j["total"] = total;
    j["showing"] = static_cast<int>(entries.size());
    j["has_more"] = static_cast<int>(entries.size()) < total;
    if (commit) j["commit"] = commit->commit;
    // Says that the condition was checked: older servers do not know it.
    if (!if_content_hash.empty()) j["content_hash"] = if_content_hash;
    add_file_gaps(j, find_file_gaps(index, target_fid));
    if (outline.locals_left_out > 0) {
        j["locals_left_out"] = outline.locals_left_out;
    }
    if (!ambiguous_paths.empty()) {
        j["ambiguous"] = std::move(ambiguous_paths);
        j["ambiguous_total"] = ambiguous_total;
    }

    // Optional imports
    if (show_imports) {
        auto fc = index.file_content_store().get_file(target_fid);
        // Imports are stored on FileInfo which isn't directly accessible
        // from the current C++ API. Return empty for now.
        j["imports"] = nlohmann::json::array();
    }

    // Optional stats
    if (show_stats) {
        const FileOutlineStats counts = file_outline_stats(symbols);
        nlohmann::json stats;
        stats["symbol_count"] = counts.symbols;
        stats["function_count"] = counts.functions;
        stats["type_count"] = counts.types;
        stats["exported_count"] = counts.exported;
        stats["max_complexity"] = counts.max_complexity;
        stats["avg_complexity"] = counts.avg_complexity.value_or(0.0);
        j["stats"] = stats;
    }

    json_response(res, j);
}

}  // namespace lci
