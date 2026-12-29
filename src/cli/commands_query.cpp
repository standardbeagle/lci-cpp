#include <lci/cli/commands.h>

#include "name_aggregation.h"
#include "commands_shared.h"
#include "print_element.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>

#include <lci/core/callers_report.h>
#include <lci/core/element_levels.h>
#include <lci/git/request.h>
#include <lci/indexing/pipeline_scanner.h>
#include <lci/semantic/fuzzy_matcher.h>
#include <nlohmann/json.hpp>

#include "ast_filters.h"
#include "symbol_filters.h"
#include "tree_formatter.h"

namespace lci {
namespace cli {

namespace fs = std::filesystem;

namespace {
/// What a reader gets who asks for no levels (kDefaultLevels).
constexpr const char* kDefaultLevelWords = "tags,name,signature";
}  // namespace

// -- git-analyze command ------------------------------------------------------

int run_git_analyze(const GlobalFlags& flags, const std::string& scope,
                    const std::string& base_ref, const std::string& target_ref,
                    const std::vector<std::string>& focus, double threshold,
                    int max_findings, bool json_output) {
    // Refused here, before a server is started for a request it would refuse.
    nlohmann::json request = {{"scope", scope},
                              {"base_ref", base_ref},
                              {"target_ref", target_ref},
                              {"similarity_threshold", threshold},
                              {"max_findings", max_findings}};
    if (!focus.empty()) request["focus"] = focus;
    git::AnalysisParams parsed;
    if (std::string error;
        !git::parse_analysis_request(request, parsed, error)) {
        std::cerr << "Error: " << error << "\n";
        return 1;
    }

    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }

    std::string conn_err;
    auto client = ensure_server_running(cfg, flags, conn_err);
    if (!client) {
        std::cerr << "Error: " << conn_err << "\n";
        return 1;
    }

    // Change analysis compares changed symbols against the whole index and
    // can far exceed the default 30s read timeout on large repos; the
    // request is legitimate long-work, so give it a long leash instead of
    // failing with a misleading "failed to connect".
    client->set_timeout(std::chrono::minutes(5));

    GitAnalyzeRequest req;
    req.scope = scope;
    req.base_ref = base_ref;
    req.target_ref = target_ref;
    req.focus = focus;
    req.similarity_threshold = threshold;
    req.max_findings = max_findings;

    std::string analyze_err;
    auto result = client->git_analyze(req, analyze_err);
    if (!result) {
        std::cerr << "Error: analysis failed: " << analyze_err << "\n";
        return 1;
    }

    const auto& report =
        (result->contains("report") && (*result)["report"].is_object())
            ? (*result)["report"]
            : *result;

    if (json_output) {
        std::cout << report.dump(2) << "\n";
        return 0;
    }
    // Without a repository there is no report to print, only a reason.
    if (!result->value("available", true)) {
        std::cerr << "Error: " << result->value("reason", "git unavailable")
                  << "\n";
        return 1;
    }

    // Text output matching Go implementation
    std::printf("Git Change Analysis\n");
    std::printf("==================\n\n");

    // The default scope reads the git INDEX only, so a dirty tree with
    // nothing staged reports "Files changed: 0" — which reads as "no work
    // in progress" and sent users away thinking the tool was broken. Name
    // the scope boundary whenever the staged scope comes back empty.
    if (scope == "staged" && report.contains("summary") &&
        report["summary"].value("files_changed", 0) == 0) {
        std::printf(
            "note: scope 'staged' analyzes staged (git index) changes only;"
            " use `-s wip` for uncommitted working-tree changes\n\n");
    }

    if (report.contains("summary")) {
        auto& summary = report["summary"];
        std::printf("Summary\n");
        std::printf("-------\n");
        std::printf("Files changed: %d | Symbols: +%d ~%d\n",
                    summary.value("files_changed", 0),
                    summary.value("symbols_added", 0),
                    summary.value("symbols_modified", 0));
        std::printf("Issues: %d duplicates, %d naming | Risk: %.0f%%\n",
                    summary.value("duplicates_found", 0),
                    summary.value("naming_issues_found", 0),
                    summary.value("risk_score", 0.0) * 100.0);

        if (summary.contains("top_recommendation") &&
            !summary["top_recommendation"].get<std::string>().empty()) {
            std::printf("\nTop recommendation: %s\n",
                        summary["top_recommendation"]
                            .get<std::string>()
                            .c_str());
        }
    }

    if (report.contains("duplicates") && report["duplicates"].is_array()) {
        auto& dups = report["duplicates"];
        if (!dups.empty()) {
            std::printf("\nDuplicates\n");
            std::printf("----------\n");
            for (const auto& dup : dups) {
                std::string severity = dup.value("severity", "");
                for (auto& c : severity) c = static_cast<char>(std::toupper(c));
                std::printf("[%s] %s duplicate (%.0f%%)\n", severity.c_str(),
                            dup.value("type", "").c_str(),
                            dup.value("similarity", 0.0) * 100.0);
                if (dup.contains("new_code")) {
                    std::printf("  New: %s:%d (%s)\n",
                                dup["new_code"].value("file_path", "").c_str(),
                                dup["new_code"].value("start_line", 0),
                                dup["new_code"]
                                    .value("symbol_name", "")
                                    .c_str());
                }
                if (dup.contains("existing_code")) {
                    std::printf(
                        "  Existing: %s:%d (%s)\n",
                        dup["existing_code"].value("file_path", "").c_str(),
                        dup["existing_code"].value("start_line", 0),
                        dup["existing_code"]
                            .value("symbol_name", "")
                            .c_str());
                }
                std::printf("  -> %s\n",
                            dup.value("suggestion", "").c_str());
            }
        }
    }

    if (report.contains("naming_issues") &&
        report["naming_issues"].is_array()) {
        auto& issues = report["naming_issues"];
        if (!issues.empty()) {
            std::printf("\nNaming Issues\n");
            std::printf("-------------\n");
            for (const auto& issue : issues) {
                std::string severity = issue.value("severity", "");
                for (auto& c : severity)
                    c = static_cast<char>(std::toupper(c));
                std::printf("[%s] %s\n", severity.c_str(),
                            issue.value("issue_type", "").c_str());
                if (issue.contains("new_symbol")) {
                    std::printf(
                        "  Symbol: %s (%s:%d)\n",
                        issue["new_symbol"].value("name", "").c_str(),
                        issue["new_symbol"].value("file_path", "").c_str(),
                        issue["new_symbol"].value("line", 0));
                }
                std::printf("  Issue: %s\n",
                            issue.value("issue", "").c_str());
                std::printf("  -> %s\n",
                            issue.value("suggestion", "").c_str());
            }
        }
    }

    if (report.contains("metrics_issues") &&
        report["metrics_issues"].is_array()) {
        auto& issues = report["metrics_issues"];
        if (!issues.empty()) {
            std::printf("\nMetrics Issues\n");
            std::printf("--------------\n");
            for (const auto& issue : issues) {
                std::string severity = issue.value("severity", "");
                for (auto& c : severity)
                    c = static_cast<char>(std::toupper(c));
                std::printf("[%s] %s\n", severity.c_str(),
                            issue.value("issue_type", "").c_str());
                if (issue.contains("symbol")) {
                    std::printf(
                        "  Symbol: %s (%s:%d)\n",
                        issue["symbol"].value("name", "").c_str(),
                        issue["symbol"].value("file_path", "").c_str(),
                        issue["symbol"].value("line", 0));
                }
                std::printf("  Issue: %s\n",
                            issue.value("issue", "").c_str());
                std::printf("  -> %s\n",
                            issue.value("suggestion", "").c_str());
            }
        }
    }

    if (report.contains("metadata")) {
        auto& meta = report["metadata"];
        std::printf("\nAnalysis: %s -> %s (%dms)\n",
                    meta.value("base_ref", "").c_str(),
                    meta.value("target_ref", "").c_str(),
                    meta.value("analysis_time_ms", 0));
    }

    return 0;
}

// -- symbols command ----------------------------------------------------------

namespace {

// Returns true if `s` contains glob metacharacters. A bare substring
// returns false and is intended to be passed to the server's substring
// file filter unchanged.
bool sym_is_glob_pattern(std::string_view s) {
    for (char c : s) {
        if (c == '*' || c == '?' || c == '[') return true;
    }
    return false;
}

// Single-segment glob matcher (Go `filepath.Match` semantics for the
// simple forms `lci symbols --file` accepts). `*` matches any run of
// non-`/`, `?` matches any single non-`/`. Iterative implementation with
// star-backtracking; no recursion.
bool sym_glob_match(std::string_view pattern, std::string_view text) {
    size_t px = 0, tx = 0;
    size_t star_px = std::string_view::npos;
    size_t star_tx = 0;

    while (tx < text.size()) {
        if (px < pattern.size() && pattern[px] == '*') {
            // Single * — does not cross '/'.
            star_px = px + 1;
            star_tx = tx;
            ++px;
            continue;
        }
        if (px < pattern.size() && pattern[px] == '?') {
            if (text[tx] != '/') {
                ++px;
                ++tx;
                continue;
            }
        } else if (px < pattern.size() && pattern[px] == text[tx]) {
            ++px;
            ++tx;
            continue;
        }
        // Backtrack to last star (but only if neither side has crossed '/').
        if (star_px != std::string_view::npos && text[star_tx] != '/') {
            px = star_px;
            ++star_tx;
            tx = star_tx;
            continue;
        }
        return false;
    }
    while (px < pattern.size() && pattern[px] == '*') ++px;
    return px == pattern.size();
}

bool sym_glob_match_path_or_basename(std::string_view pattern,
                                     std::string_view path) {
    if (sym_glob_match(pattern, path)) return true;
    auto slash = path.find_last_of('/');
    if (slash == std::string_view::npos) return false;
    return sym_glob_match(pattern, path.substr(slash + 1));
}

nlohmann::json sym_apply_file_glob(nlohmann::json symbols,
                                   std::string_view pattern) {
    if (pattern.empty()) return symbols;
    if (!symbols.is_array()) return symbols;
    nlohmann::json out = nlohmann::json::array();
    for (auto& s : symbols) {
        std::string fpath = s.value("file", "");
        if (sym_glob_match_path_or_basename(pattern, fpath)) {
            out.push_back(std::move(s));
        }
    }
    return out;
}

// Sort key extractors — each returns a comparable tuple. Stable sort over
// the input array, secondary key is original index (preserved by
// std::stable_sort).
nlohmann::json sym_sort_symbols(nlohmann::json symbols,
                                std::string_view sort_key) {
    if (sort_key.empty()) return symbols;
    if (!symbols.is_array()) return symbols;

    auto vec = symbols.get<std::vector<nlohmann::json>>();

    if (sort_key == "complexity") {
        std::stable_sort(vec.begin(), vec.end(),
                         [](const nlohmann::json& a, const nlohmann::json& b) {
                             return a.value("complexity", 0) >
                                    b.value("complexity", 0);
                         });
    } else if (sort_key == "refs") {
        std::stable_sort(
            vec.begin(), vec.end(),
            [](const nlohmann::json& a, const nlohmann::json& b) {
                int ra = a.value("incoming_refs", 0) +
                         a.value("outgoing_refs", 0);
                int rb = b.value("incoming_refs", 0) +
                         b.value("outgoing_refs", 0);
                return ra > rb;
            });
    } else if (sort_key == "line") {
        std::stable_sort(
            vec.begin(), vec.end(),
            [](const nlohmann::json& a, const nlohmann::json& b) {
                std::string fa = a.value("file", "");
                std::string fb = b.value("file", "");
                if (fa != fb) return fa < fb;
                return a.value("line", 0) < b.value("line", 0);
            });
    } else if (sort_key == "params") {
        std::stable_sort(vec.begin(), vec.end(),
                         [](const nlohmann::json& a, const nlohmann::json& b) {
                             return a.value("parameter_count", 0) >
                                    b.value("parameter_count", 0);
                         });
    } else {
        // Default + unknown -> name (ascending).
        std::stable_sort(vec.begin(), vec.end(),
                         [](const nlohmann::json& a, const nlohmann::json& b) {
                             return a.value("name", "") < b.value("name", "");
                         });
    }

    nlohmann::json out = nlohmann::json::array();
    for (auto& s : vec) out.push_back(std::move(s));
    return out;
}

nlohmann::json sym_apply_max_limit(nlohmann::json symbols, int max_results) {
    if (max_results <= 0) return symbols;
    if (!symbols.is_array()) return symbols;
    if (static_cast<int>(symbols.size()) <= max_results) return symbols;
    nlohmann::json out = nlohmann::json::array();
    for (int i = 0; i < max_results; ++i) {
        out.push_back(std::move(symbols[i]));
    }
    return out;
}

}  // namespace

namespace symbol_filters {

bool is_glob_pattern(std::string_view s) { return sym_is_glob_pattern(s); }

bool glob_match(std::string_view pattern, std::string_view text) {
    return sym_glob_match(pattern, text);
}

bool glob_match_path_or_basename(std::string_view pattern,
                                 std::string_view path) {
    return sym_glob_match_path_or_basename(pattern, path);
}

nlohmann::json apply_file_glob(nlohmann::json symbols,
                               std::string_view pattern) {
    return sym_apply_file_glob(std::move(symbols), pattern);
}

nlohmann::json sort_symbols(nlohmann::json symbols,
                            std::string_view sort_key) {
    return sym_sort_symbols(std::move(symbols), sort_key);
}

nlohmann::json apply_max_limit(nlohmann::json symbols, int max_results) {
    return sym_apply_max_limit(std::move(symbols), max_results);
}

}  // namespace symbol_filters

namespace {
void print_what_has_no_symbol(const nlohmann::json& result) {
    if (const std::string reason = result.value("symbols_unknown", "");
        !reason.empty()) {
        std::printf("  symbols unknown (%s): this file was indexed as text "
                    "only; search it or read it\n",
                    reason.c_str());
    }
    if (const int unread = result.value("unread_parts", 0); unread > 0) {
        std::printf("  ... %d part%s of the file could not be parsed, from line "
                    "%d on; symbols there can be missing: read the file\n",
                    unread, unread == 1 ? "" : "s",
                    result.value("first_unread_line", 0));
    }
    const int bodiless = result.value("declarations_without_body", 0);
    if (bodiless == 0) return;
    std::printf("  ... %d declaration%s without a body not listed; read the "
                "file for %s\n",
                bodiless, bodiless == 1 ? "" : "s",
                bodiless == 1 ? "it" : "them");
}
}  // namespace

int run_symbols(const GlobalFlags& flags, const std::string& kind,
                bool exported, const std::string& file,
                const std::string& name, const std::string& receiver,
                int min_complexity, int max_complexity,
                const std::string& sort, int max_results,
                const std::string& levels, bool json_output) {
    // Also when nothing matches, and then no answer would say so.
    if (std::string error; !levels.empty() && !parse_levels(levels, error)) {
        std::cerr << "Error: " << error << "\n";
        return 1;
    }
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }

    std::string conn_err;
    auto client = ensure_server_running(cfg, flags, conn_err);
    if (!client) {
        std::cerr << "Error: " << conn_err << "\n";
        return 1;
    }

    // Decide whether the --file value is a glob (`*`, `?`, `[`) or a plain
    // substring. The C++ server only does substring matching on `file`, so
    // a glob like `*.cpp` would drop almost everything if forwarded. We keep
    // server-side filtering for non-glob inputs (faster) and post-process
    // glob inputs client-side.
    const bool file_is_glob = sym_is_glob_pattern(file);

    ListSymbolsRequest req;
    req.kind = kind;
    if (!file_is_glob) {
        req.file = file;
    }
    req.name = name;
    req.receiver = receiver;
    req.sort = sort;
    if (exported) {
        req.exported = true;
    }
    if (min_complexity > 0) {
        req.min_complexity = min_complexity;
    }
    if (max_complexity > 0) {
        req.max_complexity = max_complexity;
    }

    // The server sorts before it cuts a page (500 rows at most), so --max rows
    // are the answer. It collects and sorts every symbol again for each page:
    // read no page that is not needed. A glob --file is filtered here, and
    // needs them all: a match past the first page would be reported absent.
    constexpr int kSymbolsPageSize = 500;
    const int effective_max = max_results > 0 ? max_results : 50;
    const int rows_needed =
        file_is_glob ? std::numeric_limits<int>::max() : effective_max;

    nlohmann::json all_symbols = nlohmann::json::array();
    nlohmann::json result;
    for (;;) {
        req.offset = static_cast<int>(all_symbols.size());
        req.max = std::min(kSymbolsPageSize, rows_needed - req.offset);
        std::string sym_err;
        auto page = client->list_symbols(req, sym_err);
        if (!page) {
            std::cerr << "Error: list symbols failed: " << sym_err << "\n";
            return 1;
        }
        size_t rows = 0;
        if (page->contains("symbols") && (*page)["symbols"].is_array()) {
            rows = (*page)["symbols"].size();
            for (auto& s : (*page)["symbols"]) {
                all_symbols.push_back(std::move(s));
            }
        }
        result = std::move(*page);
        if (static_cast<int>(rows) < req.max) break;  // short page
        if (static_cast<int>(all_symbols.size()) >= rows_needed) break;
    }

    // Client-side post-processing: glob file filter, sort, then --max.
    nlohmann::json symbols_arr = std::move(all_symbols);
    if (file_is_glob) {
        symbols_arr = sym_apply_file_glob(std::move(symbols_arr), file);
    }
    symbols_arr = sym_sort_symbols(std::move(symbols_arr), sort);

    const int total_after_filter = file_is_glob
                                       ? static_cast<int>(symbols_arr.size())
                                       : result.at("total").get<int>();
    symbols_arr = sym_apply_max_limit(std::move(symbols_arr), effective_max);

    // Update the response envelope so JSON consumers see the post-processed
    // counts and ordering. `total` counts every match, after the
    // client-side glob; `showing` is what we're emitting now;
    // `has_more` is true iff the user's --max truncated the set.
    int showing = static_cast<int>(symbols_arr.size());
    result["symbols"] = symbols_arr;
    result["total"] = total_after_filter;
    result["showing"] = showing;
    result["has_more"] = showing < total_after_filter;

    // Programs read the older fields unless they ask for levels.
    if (json_output && levels.empty()) {
        std::cout << result.dump(2) << "\n";
        return 0;
    }
    if (showing > 0) {
        InspectSymbolRequest shown;
        shown.rows = true;
        shown.levels = levels.empty() ? kDefaultLevelWords : levels;
        for (const auto& sym : symbols_arr) {
            if (!shown.id.empty()) shown.id += ',';
            shown.id += sym.at("object_id").get_ref<const std::string&>();
        }
        std::string error;
        auto told = client->inspect_symbol(shown, error);
        if (told && told->at("symbols").size() != symbols_arr.size()) {
            error = "the index changed meanwhile; ask again";
            told.reset();
        }
        if (!told) {
            std::cerr << "Error: list symbols failed: " << error << "\n";
            return 1;
        }
        result["symbols"] = std::move(told->at("symbols"));
        if (told->contains("costs")) result["costs"] = told->at("costs");
    }
    if (json_output) {
        std::cout << result.dump(2) << "\n";
        return 0;
    }

    for (const auto& sym : result["symbols"]) print_element(sym);

    if (showing < total_after_filter) {
        std::printf("\n(%d of %d shown, use --max to see more)\n", showing,
                    total_after_filter);
    }
    print_what_has_no_symbol(result);
    print_costs(result);

    return 0;
}

// -- inspect command ----------------------------------------------------------

int run_inspect(const GlobalFlags& flags, const std::string& name,
                const std::string& type, const std::string& file,
                const std::string& levels, bool json_output) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }

    std::string conn_err;
    auto client = ensure_server_running(cfg, flags, conn_err);
    if (!client) {
        std::cerr << "Error: " << conn_err << "\n";
        return 1;
    }

    InspectSymbolRequest req;
    req.name = name;
    req.type = type;
    req.file = file;
    if (levels.empty() && json_output) {
        req.include = "all";  // the older fields, which programs read
    } else {
        req.levels = levels.empty() ? kDefaultLevelWords : levels;
    }

    std::string insp_err;
    auto result = client->inspect_symbol(req, insp_err);
    if (!result) {
        std::cerr << "Error: inspect failed: " << insp_err << "\n";
        return 1;
    }

    if (json_output) {
        // JSON shape on a miss is spec-pinned (inspect-missing-json:
        // count 0, symbols [], exit 0) — no diagnosis lines here.
        std::cout << result->dump(2) << "\n";
        return 0;
    }

    // Text output matching Go implementation
    if (!result->contains("symbols") || !(*result)["symbols"].is_array() ||
        (*result)["symbols"].empty()) {
        // A miss used to print NOTHING and exit 0 — indistinguishable from
        // a crash or an empty pipe. Diagnose like `lci def`: name the miss,
        // offer near-miss candidates, keep exit 0 ("no result" answers a
        // valid query; nonzero stays reserved for real failures).
        std::printf("no symbol in index named %s\n", name.c_str());
        print_symbol_suggestions(*client, name);
        return 0;
    }
    for (const auto& sym : (*result)["symbols"]) print_element(sym);
    print_costs(*result);
    return 0;
}

// -- show command -------------------------------------------------------------

namespace {

std::string other_words(const nlohmann::json& words) {
    std::string out;
    for (const auto& w : words) {
        if (!out.empty()) out += ", ";
        out += w.at("word").get<std::string>() + " (" +
               std::to_string(w.at("elements").get<int>()) + ")";
    }
    return out;
}

void print_word(const nlohmann::json& use) {
    const std::string word = use.at("word");
    if (use.contains("term")) {
        const auto& term = use["term"];
        std::cout << word << ": the term here is \""
                  << term.at("name").get<std::string>() << "\" ("
                  << term.at("file").get<std::string>() << ")";
        const std::string meaning = term.at("meaning");
        if (!meaning.empty()) std::cout << ": " << meaning;
        const auto print_names = [&](const char* key, const char* label) {
            std::string names;
            for (const auto& name : term.value(key, nlohmann::json::array())) {
                names += (names.empty() ? "" : ", ") + name.get<std::string>();
            }
            if (!names.empty()) std::cout << label << names;
        };
        print_names("in_code", "; in the code: ");
        print_names("avoid", "; not to be used: ");
        std::cout << "\n";
    }
    std::cout << word << ": in the name of "
              << use.at("elements_named").get<int>() << " elements";
    if (use.contains("names_where_comments_say_it")) {
        std::cout << "; where comments say it, names say "
                  << other_words(use["names_where_comments_say_it"]);
    }
    if (use.contains("guesses")) {
        const std::string guesses = other_words(use["guesses"]);
        std::cout << "; nothing in this project explains it"
                  << (guesses.empty() ? ""
                                      : ", usual synonyms in names here: " +
                                            guesses);
    }
    std::cout << "\n";
}

}  // namespace

int run_dict(const GlobalFlags& flags, const std::string& question,
             int max_elements, const std::string& at, const std::string& levels,
             bool json_output) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }
    std::string error;
    auto client = ensure_server_running(cfg, flags, error);
    if (client && !at.empty()) client->set_timeout(Client::kCommitTimeout);
    const auto answer =
        client ? client->dict(question, max_elements, levels, {}, at, error)
               : std::nullopt;
    if (!answer) {
        std::cerr << "Error: dict failed: " << error << "\n";
        return 1;
    }
    const auto& elements = answer->at("elements");
    bool known = !elements.empty();
    for (const auto& use : answer->at("words")) {
        known = known || use.contains("term") ||
                use.at("elements_named").get<int>() > 0;
    }
    if (json_output) {
        std::cout << answer->dump(2) << "\n";
        return known ? 0 : 1;
    }
    for (const auto& use : answer->at("words")) print_word(use);
    std::cout << std::flush;
    for (const auto& element : elements) print_element(element);
    if (!elements.empty()) print_costs(*answer);
    return known ? 0 : 1;
}

int run_name_check(const GlobalFlags& flags, const std::string& name,
                   const std::string& kind, const std::string& file,
                   int max_elements, const std::string& levels,
                   bool json_output) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 2;
    }
    std::string error;
    auto client = ensure_server_running(cfg, flags, error);
    const auto answer = client ? client->name_check(name, kind, file,
                                                    max_elements, levels, error)
                               : std::nullopt;
    if (!answer) {
        std::cerr << "Error: name-check failed: " << error << "\n";
        return 2;
    }
    const auto& findings = answer->at("findings");
    if (json_output) {
        std::cout << answer->dump(2) << "\n";
        return findings.empty() ? 0 : 1;
    }
    for (const auto& finding : findings) {
        std::cout << finding.value("issue_type", "") << ": "
                  << finding.value("issue", "") << "\n  -> "
                  << finding.value("suggestion", "") << "\n";
    }
    if (findings.empty()) {
        std::cout << "Nothing here speaks against '" << name << "'.\n";
    }
    const auto& elements = answer->at("elements");
    if (!elements.empty()) {
        std::cout << "What a search for its words finds:\n" << std::flush;
        for (const auto& element : elements) print_element(element);
        print_costs(*answer);
    }
    return findings.empty() ? 0 : 1;
}

int run_show(const GlobalFlags& flags, const std::vector<std::string>& targets,
             int max_lines, const std::string& at, const std::string& levels,
             bool json_output) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }
    std::string error;
    auto client = ensure_server_running(cfg, flags, error);
    if (client && !at.empty()) client->set_timeout(Client::kCommitTimeout);
    auto shown = client ? client->show(targets, max_lines, at, error, levels)
                        : std::nullopt;
    if (!shown) {
        std::cerr << "Error: show failed: " << error << "\n";
        return 1;
    }
    if (json_output) {
        std::cout << shown->dump(2) << "\n";
    } else if (!levels.empty()) {
        for (const auto& sym : shown->at("symbols")) print_element(sym);
        std::cout << std::flush << shown->value("text", "");
        print_costs(*shown);
    } else {
        std::cout << shown->at("text").get_ref<const std::string&>();
    }
    return shown->at("not_found").empty() ? 0 : 1;
}

// -- changed command ----------------------------------------------------------

int run_changed(const GlobalFlags& flags, const std::string& range,
                bool json_output) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }
    std::string error;
    auto client = ensure_server_running(cfg, flags, error);
    if (client) client->set_timeout(Client::kCommitTimeout);
    const auto found = client ? client->changed(range, error) : std::nullopt;
    if (!found) {
        std::cerr << "Error: changed failed: " << error << "\n";
        return 1;
    }
    if (json_output) {
        std::cout << found->dump(2) << "\n";
        return 0;
    }
    std::string file;
    for (const auto& f : found->at("functions")) {
        if (f.at("file") != file) {
            file = f.at("file").get<std::string>();
            std::cout << file << "\n";
        }
        const std::string change = f.at("change");
        const int before = f.value("lines_before", 0);
        const int after = f.value("lines_after", 0);
        std::cout << "  " << change << " " << f.at("name").get<std::string>();
        if (change == "removed") {
            std::cout << ", " << before << " lines\n";
            continue;
        }
        std::cout << ":" << f.at("line").get<int>() << ", ";
        if (change == "changed" && before != after) {
            std::cout << before << " -> ";
        }
        std::cout << after << " lines\n";
    }
    const auto& others = found->at("other_files");
    if (!others.empty()) {
        std::cout << "Changed outside of the functions lci knows:\n";
        for (const auto& path : others) {
            std::cout << "  " << path.get<std::string>() << "\n";
        }
    }
    const auto& unknown = found->at("not_compared");
    if (!unknown.empty()) {
        std::cout << "Not compared:\n";
        for (const auto& path : unknown) {
            std::cout << "  " << path.at("file").get<std::string>() << " ("
                      << path.at("reason").get<std::string>() << ")\n";
        }
    }
    if (others.empty() && unknown.empty() && found->at("functions").empty()) {
        std::cout << "No indexed file changed.\n";
    }
    return 0;
}

// -- browse command -----------------------------------------------------------

namespace {

/// Says what the outline left out, in the answer itself and with the command
/// that shows it.
void print_browse_left_out(const nlohmann::json& result,
                           const std::string& file_path, const std::string& at,
                           const std::string& kind, bool exported,
                           const std::string& sort, bool show_locals) {
    std::string command = "lci browse '" + file_path + "'";
    if (!at.empty()) command += " --at '" + at + "'";
    if (!kind.empty()) command += " --kind " + kind;
    if (exported) command += " --exported";
    if (!sort.empty() && sort != "line") command += " --sort " + sort;
    if (show_locals) command += " --locals";

    const int total = result.value("total", 0);
    const int left_out = total - static_cast<int>(result["symbols"].size());
    const int locals = result.value("locals_left_out", 0);
    if (left_out > 0) {
        std::printf("  ... %d of %d symbols not shown; all of them: %s "
                    "--max %d\n",
                    left_out, total, command.c_str(), total);
    }
    print_what_has_no_symbol(result);
    if (locals > 0) {
        std::printf("  ... %d local variable%s left out; with them: %s "
                    "--locals --max %d\n",
                    locals, locals == 1 ? "" : "s", command.c_str(),
                    total + locals);
    }
}

}  // namespace

int run_browse(const GlobalFlags& flags, const std::string& file_path,
               const std::string& at,
               const std::string& kind, bool exported,
               const std::string& sort, int max_results, bool show_locals,
               bool show_imports, bool show_stats, const std::string& levels,
               bool json_output) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }

    std::string conn_err;
    auto client = ensure_server_running(cfg, flags, conn_err);
    if (!client) {
        std::cerr << "Error: " << conn_err << "\n";
        return 1;
    }

    if (!at.empty()) client->set_timeout(Client::kCommitTimeout);

    BrowseFileRequest req;
    req.file = file_path;
    req.at = at;
    req.kind = kind;
    req.sort = sort;
    req.max = max_results;
    req.locals = show_locals;
    req.show_imports = show_imports;
    req.show_stats = show_stats;
    req.levels = levels.empty() && !json_output ? kDefaultLevelWords : levels;
    if (exported) {
        req.exported = true;
    }

    std::string browse_err;
    auto result = client->browse_file(req, browse_err);
    if (!result) {
        std::cerr << "Error: browse failed: " << browse_err << "\n";
        return 1;
    }

    if (json_output) {
        std::cout << result->dump(2) << "\n";
        return 0;
    }

    // Text output matching Go implementation
    if (result->contains("file")) {
        auto& fi = (*result)["file"];
        std::printf("File: %s", fi.value("path", "").c_str());
        std::string lang = fi.value("language", "");
        if (!lang.empty()) {
            std::printf(" (%s)", lang.c_str());
        }
        std::printf("\n");
    }
    if (result->contains("ambiguous")) {
        const auto& paths = (*result)["ambiguous"];
        const int total = result->value("ambiguous_total", 0);
        std::printf("%d files end in this path; this is the first. Give "
                    "more of the path for another:\n",
                    total);
        for (const auto& path : paths)
            std::printf("  %s\n", path.get<std::string>().c_str());
        if (const int more = total - static_cast<int>(paths.size()); more > 0)
            std::printf("  ... and %d more (lci list names every file)\n",
                        more);
    }

    if (result->contains("stats") && !(*result)["stats"].is_null()) {
        auto& st = (*result)["stats"];
        std::printf("Stats: %d symbols (%d functions, %d types, %d exported)",
                    st.value("symbol_count", 0),
                    st.value("function_count", 0), st.value("type_count", 0),
                    st.value("exported_count", 0));
        double avg_comp = st.value("avg_complexity", 0.0);
        if (avg_comp > 0) {
            std::printf(", avg complexity: %.1f, max: %d", avg_comp,
                        st.value("max_complexity", 0));
        }
        std::printf("\n");
    }

    if (result->contains("imports") && (*result)["imports"].is_array() &&
        !(*result)["imports"].empty()) {
        std::printf("\nImports:\n");
        for (const auto& imp : (*result)["imports"]) {
            std::printf("  %s\n", imp.get<std::string>().c_str());
        }
    }

    if (result->contains("symbols") && (*result)["symbols"].is_array()) {
        int total = result->value("total", 0);
        std::printf("\nSymbols (%d):\n", total);
        for (const auto& sym : (*result)["symbols"]) {
            print_element(sym, "  ");
        }
        print_browse_left_out(*result, file_path, at, kind, exported, sort,
                              show_locals);
        print_costs(*result);
    }

    return 0;
}

}  // namespace cli
}  // namespace lci
