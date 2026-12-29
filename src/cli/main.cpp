#if defined(__linux__)
#include <malloc.h>  // defines __GLIBC__ (via features.h) + mallopt
#endif
#include <lci/cli/commands.h>
#include <lci/core/symbol_source.h>
#include <lci/indexing/pipeline_scanner.h>
#include <lci/search/element_search.h>
#include <lci/version.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>

#include <CLI/CLI.hpp>

#include "hook.h"
#include "profiling.h"

namespace {

// CLI11 never assigns a dash-prefixed token to a positional: it classifies
// any `-x...` token as a short-option candidate and errors out before the
// required `pattern` positional is populated, so `lci search '->next'`
// aborted with "pattern is required" before query_parser.h ran at all.
// The discriminator for C++ arrow content (member-access patterns like
// `->next`) is a '-' immediately followed by '>'. Escape such tokens by
// replacing the leading '-' with a sentinel byte before parsing, and
// restore it in the positional-bound strings inside the subcommand
// callbacks (callbacks run during parse(), so restoration must happen
// there, not after parse returns). Genuine options like `-m 5` or
// `--json` are untouched — option validation stays fully in force.
constexpr char kArrowEscape = '\x01';

void escape_arrow_tokens(std::vector<std::string>& args) {
    for (auto& a : args) {
        if (a.size() >= 2 && a[0] == '-' && a[1] == '>') a[0] = kArrowEscape;
    }
}

void restore_arrow_token(std::string& s) {
    if (!s.empty() && s[0] == kArrowEscape) s[0] = '-';
}

void restore_arrow_tokens(std::vector<std::string>& v) {
    for (auto& s : v) restore_arrow_token(s);
}

}  // namespace

static constexpr const char* kAtHelp =
    "Read the code of this commit, branch or tag instead of the files on the "
    "disk";

static constexpr const char* kLevelsHelp =
    "What to say of each symbol, comma-separated: tags, name, signature, "
    "summary, body, parent, related, meta, or all (every one but body). "
    "Default: tags,name,signature";

/// An unset variable in `--at "$BASE"` must not read the files on the disk.
static std::string names_a_ref(const std::string& at) {
    return at.empty() ? "names no commit, branch or tag" : "";
}

int main(int argc, char* argv[]) {
    using namespace lci::cli;

#if defined(__GLIBC__)
    // Cap glibc malloc arenas. Default is 8 x cores (96 on a 12-core
    // box); parallel indexing spreads allocations across them and each
    // arena retains its own free-block slack, so RSS carries dozens of
    // half-empty arenas long after the parse peak. Four arenas keep
    // enough write-parallelism for the worker pool while bounding slack;
    // the lock-free read path does not allocate, so query latency is
    // unaffected. Measured with the same server-RSS A/B as malloc_trim.
    mallopt(M_ARENA_MAX, 4);
#endif

    CLI::App app{"Lightning fast code indexing for AI assistants"};
    app.set_version_flag("--version,-V",
                         std::string("lci version ") + lci::kVersion);

    // -- Global flags ---------------------------------------------------------
    // Fully qualified: the Win32 SDK (winbase.h, pulled in transitively by
    // CLI11 on Windows) declares a global GlobalFlags() function that otherwise
    // collides with lci::cli::GlobalFlags under the using-directive above.
    lci::cli::GlobalFlags gflags;
    app.add_option("-c,--config", gflags.config_path, "Config file path")
        ->default_val(".lci.kdl");
    app.add_flag("-d,--daemon", gflags.daemon, "Run as daemon");
    app.add_option("--include", gflags.include,
                   "Include files matching glob patterns");
    app.add_option("--exclude", gflags.exclude,
                   "Exclude files matching glob patterns");
    app.add_option("-r,--root", gflags.root,
                   "Project root directory to index (overrides config)");
    app.add_flag("--test-run", gflags.test_run,
                 "Show files that would be indexed without processing")
        ->group("");  // hidden
    // Hidden global profile flags (Go parity: cmd/lci/main.go:108-115). When
    // gperftools is linked, these write CPU/heap profiles. When not, the
    // runtime path fails fast with a clear error — no silent no-op.
    app.add_option("--profile-cpu", gflags.profile_cpu_path,
                   "Write CPU profile to file (requires gperftools)")
        ->group("");
    app.add_option("--profile-memory", gflags.profile_memory_path,
                   "Write memory (heap) profile to file (requires gperftools)")
        ->group("");

    // -- Search subcommand ----------------------------------------------------
    auto* search_cmd =
        app.add_subcommand(
               "search",
               "Search for pattern in codebase (literal substring match; "
               "whitespace is part of the pattern, not a word separator)")
            ->alias("s");

    std::string search_pattern;
    search_cmd->add_option("pattern", search_pattern,
                           "Search pattern (literal substring — "
                           "'foo bar' matches the exact 6-char string)")
        ->required();

    // Optional trailing path args (ripgrep `rg pattern [path...]`). A single
    // string positional followed by a vector positional: CLI11 gives `pattern`
    // the first token and `paths` every remaining positional.
    std::vector<std::string> search_paths;
    search_cmd->add_option("paths", search_paths,
                           "Optional files or directory prefixes to scope "
                           "results to (e.g. src/ or src/foo.cpp)");

    std::string search_at;
    search_cmd->add_option("--at", search_at, kAtHelp)->check(names_a_ref);
    std::string search_levels;
    search_cmd->add_option("--levels", search_levels,
                           "What to say of each element that plain words "
                           "mean, comma-separated: tags, name, signature, "
                           "summary, body, parent, related, meta, or all "
                           "(every one but body). Default: "
                           "tags,name,signature");

    int search_max_lines = 0;
    search_cmd->add_option("-m,--max-lines", search_max_lines,
                           "Max context lines (0=use blocks)");

    bool search_case_insensitive = false;
    search_cmd->add_flag("-i,--case-insensitive", search_case_insensitive,
                         "Case-insensitive search");

    bool search_json = false;
    search_cmd->add_flag("-j,--json", search_json, "Output as JSON");

    bool search_light = false;
    search_cmd->add_flag("--light", search_light,
                         "Use light search without relational data");

    std::string search_exclude;
    search_cmd->add_option("-e,--exclude", search_exclude,
                           "Exclude files matching regex pattern");

    std::string search_include;
    search_cmd->add_option("--inc,--include", search_include,
                           "Include only files matching regex pattern");

    bool search_comments_only = false;
    search_cmd->add_flag("--comments-only", search_comments_only,
                         "Search only in comments");

    bool search_code_only = false;
    search_cmd->add_flag("--code-only", search_code_only,
                         "Search only in code");

    bool search_strings_only = false;
    search_cmd->add_flag("--strings-only", search_strings_only,
                         "Search only in string literals");

    bool search_invert_match = false;
    search_cmd->add_flag("--invert-match", search_invert_match,
                         "Show lines that don't match");

    // Multiple patterns OR'd together (grep -e). `--patterns` long-only
    // because the positional arg `pattern` already occupies that name in
    // CLI11's flag namespace.
    std::vector<std::string> search_patterns;
    search_cmd->add_option("--patterns", search_patterns,
                           "Additional patterns OR'd with the positional "
                           "pattern (grep -e). Repeat for each extra pattern.");

    bool search_count = false;
    search_cmd->add_flag("--count", search_count,
                         "Return match count per file");

    bool search_files_only = false;
    search_cmd->add_flag("-l,--files-with-matches", search_files_only,
                         "Return only filenames with matches");

    bool search_word_boundary = false;
    search_cmd->add_flag("-w,--word-regexp", search_word_boundary,
                         "Match whole words only");

    bool search_regex = false;
    search_cmd->add_flag(
        "-E,--regex", search_regex,
        "Interpret pattern as RE2 regex. Patterns with a >=3-char "
        "literal substring use the trigram-seeded fast path "
        "(sub-millisecond candidate-set lookup, RE2 verification on "
        "rows). Pure-meta patterns like '\\d+' or '^[a-z]+$' fall back "
        "to a full-corpus RE2 scan (slower but correct).");

    int search_max_count = 0;
    search_cmd->add_option("--max-count", search_max_count,
                           "Max matches per file (0=unlimited)");

    bool search_ids = false;
    search_cmd->add_flag("--ids", search_ids, "Include object IDs in results");

    bool search_no_ids = false;
    search_cmd->add_flag("--no-ids", search_no_ids,
                         "Exclude object IDs from results");

    bool search_compact = false;
    search_cmd->add_flag("--compact-search,--cs", search_compact,
                         "Show compact output");

    bool search_group = false;
    search_cmd->add_flag(
        "--group", search_group,
        "Group results per file: path once, total count, per-term counts "
        "(for OR queries like 'A|B' or --patterns), and line numbers");

    std::string search_rank_by;
    search_cmd->add_option(
        "--rank-by", search_rank_by,
        "Rank results by: relevance | recency | file-type. "
        "Go-parity aliases accepted: proximity | similarity (both map "
        "to relevance — see src/cli/rank_options.h _rationale).");

    // Go-parity search-local flags (cmd/lci/main.go:168-188). Each one is
    // honored (not just parsed) — see callback + run_search wiring below.
    bool search_template_strings = false;
    search_cmd->add_flag(
        "--template-strings", search_template_strings,
        "When combined with --strings-only, also match template strings "
        "(sql``, gql``, etc.)");

    bool search_verbose = false;
    // Long-only `--verbose` (no -v short — `-v` is grep's invert-match).
    search_cmd->add_flag("--verbose", search_verbose,
                         "Show debug information on stderr");

    bool search_compare_search = false;
    search_cmd->add_flag(
        "--compare-search", search_compare_search,
        "A/B-compare legacy vs consolidated search path (Go-parity flag; "
        "C++ port has only one path — emits a stderr notice)");

    std::string search_cpu_profile_path;
    search_cmd->add_option("--cpu-profile", search_cpu_profile_path,
                           "Write search-local CPU profile to file "
                           "(requires gperftools)");

    std::string search_mem_profile_path;
    search_cmd->add_option("--mem-profile", search_mem_profile_path,
                           "Write search-local memory profile to file "
                           "(requires gperftools)");

    std::string search_context_filter;
    search_cmd->add_option("--context-filter", search_context_filter,
                           "Filter results by enclosing context: "
                           "function | class | top-level");

    search_cmd->callback([&]() {
        restore_arrow_token(search_pattern);
        restore_arrow_tokens(search_paths);
        SearchCommandOptions options{
            .pattern = search_pattern,
            .paths = search_paths,
            .at = search_at,
            .levels = search_levels,
            .max_lines = search_max_lines,
            .case_insensitive = search_case_insensitive,
            .json_output = search_json,
            .light = search_light,
            .compact = search_compact,
            .group = search_group,
            .use_regex = search_regex,
            .exclude_pattern = search_exclude,
            .include_pattern = search_include,
            .invert_match = search_invert_match,
            .extra_patterns = search_patterns,
            .count_per_file = search_count,
            .files_only = search_files_only,
            .word_boundary = search_word_boundary,
            .max_count_per_file = search_max_count,
            .include_ids = search_ids,
            .no_ids = search_no_ids,
            .comments_only = search_comments_only,
            .code_only = search_code_only,
            .strings_only = search_strings_only,
            .rank_by = search_rank_by,
            .context_filter = search_context_filter,
            .template_strings = search_template_strings,
            .verbose = search_verbose,
            .compare_search = search_compare_search,
            .cpu_profile_path = search_cpu_profile_path,
            .mem_profile_path = search_mem_profile_path,
        };
        std::exit(run_search(gflags, options));
    });

    // -- Grep subcommand ------------------------------------------------------
    auto* grep_cmd =
        app.add_subcommand("grep", "Ultra-fast text search")
            ->alias("g");

    std::string grep_pattern;
    grep_cmd->add_option("pattern", grep_pattern, "Search pattern")
        ->required();

    // Optional trailing path args (ripgrep `rg pattern [path...]`). String
    // positional then vector positional — `pattern` takes the first token,
    // `grep_paths` collects the rest.
    std::vector<std::string> grep_paths;
    grep_cmd->add_option("paths", grep_paths,
                         "Optional files or directory prefixes to scope "
                         "results to (e.g. sklearn/utils or foo.py)");

    int grep_max_results = 500;
    grep_cmd->add_option("-n,--max-results", grep_max_results,
                         "Max number of matches shown, or of files with -c "
                         "and -l (0=all)");

    // Default 0 (off): match-line only, parity with Go's `displayGrepResults`
    // which ignores --context in text mode. Users opt in with `--context N`,
    // and N>0 enables grep -C-style before/after context rendering.
    int grep_context = 0;
    grep_cmd->add_option("-C,--context", grep_context,
                         "Lines of context around matches (grep -C N)");

    bool grep_case_insensitive = false;
    grep_cmd->add_flag("-i,--case-insensitive", grep_case_insensitive,
                       "Case-insensitive search");

    bool grep_json = false;
    grep_cmd->add_flag("-j,--json", grep_json, "Output as JSON");

    std::string grep_exclude;
    grep_cmd->add_option("-e,--exclude", grep_exclude,
                         "Exclude files matching regex pattern");

    std::string grep_include;
    grep_cmd->add_option("--inc,--include", grep_include,
                         "Include only files matching regex pattern");

    bool grep_exclude_tests = false;
    grep_cmd->add_flag("--exclude-tests", grep_exclude_tests,
                       "Exclude test files");

    bool grep_exclude_comments = false;
    grep_cmd->add_flag("--exclude-comments", grep_exclude_comments,
                       "Exclude matches in comments");

    bool grep_regex = false;
    // Short form `-E` mirrors Go's `lci search -E` and GNU grep -E. The
    // previous `-R` alias is dropped to avoid an LCI-only short form that
    // diverged from Go (decision in S3 task spec). `--regex` long form is
    // unchanged so existing scripts keep working.
    grep_cmd->add_flag("-E,--regex", grep_regex,
                       "Interpret pattern as extended (RE2) regex. "
                       "Honored: when set, the positional pattern and all "
                       "--patterns entries are compiled with RE2 and matched "
                       "line-by-line against the result rows returned by the "
                       "literal-match engine.");

    bool grep_verbose = false;
    // Long-only `--verbose`. `-v` is grep's invert-match (decision: keep
    // grep convention, surface `--verbose` separately). Documented divergence
    // from Go's `-v`=verbose in cmd/lci/main.go:297.
    // _rationale: grep -v is universally understood as invert-match across
    // every grep implementation users may already know; aliasing it to verbose
    // would silently break grep muscle memory. Long-only `--verbose` is the
    // honest compromise — discoverable in --help, no shadow on -v.
    grep_cmd->add_flag("--verbose", grep_verbose,
                       "Show debug information on stderr");

    // -- Grep-compatible filter flags (parity with `lci search` and Go CLI) --
    bool grep_invert_match = false;
    grep_cmd->add_flag("-v,--invert-match", grep_invert_match,
                       "Show lines that don't match (grep -v)");

    // `--patterns` only — Go's CLI also accepts `--pattern` as an alias, but
    // CLI11 treats positional + flag names as the same namespace, so we'd
    // collide with the required positional `pattern` argument above.
    std::vector<std::string> grep_patterns;
    grep_cmd->add_option("--patterns", grep_patterns,
                         "Additional patterns OR'd with the positional pattern "
                         "(grep -e). Repeat the flag for each extra pattern.");

    bool grep_count = false;
    grep_cmd->add_flag("-c,--count", grep_count,
                       "Print match count per file instead of match lines "
                       "(grep -c)");

    bool grep_files_only = false;
    grep_cmd->add_flag("-l,--files-with-matches", grep_files_only,
                       "Print only filenames containing matches (grep -l)");

    int grep_max_count = 0;
    grep_cmd->add_option("-M,--max-count", grep_max_count,
                         "Stop after N matches per file (grep -m, 0=unlimited)");

    grep_cmd->callback([&]() {
        restore_arrow_token(grep_pattern);
        restore_arrow_tokens(grep_paths);
        GrepCommandOptions opts;
        opts.pattern = grep_pattern;
        opts.paths = grep_paths;
        opts.max_results = grep_max_results;
        opts.context_lines = grep_context;
        opts.case_insensitive = grep_case_insensitive;
        opts.json_output = grep_json;
        opts.exclude_pattern = grep_exclude;
        opts.include_pattern = grep_include;
        opts.exclude_tests = grep_exclude_tests;
        opts.exclude_comments = grep_exclude_comments;
        opts.use_regex = grep_regex;
        opts.invert_match = grep_invert_match;
        opts.extra_patterns = grep_patterns;
        opts.count_per_file = grep_count;
        opts.files_only = grep_files_only;
        opts.max_count_per_file = grep_max_count;
        opts.verbose = grep_verbose;
        std::exit(run_grep(gflags, opts));
    });

    // -- Status subcommand ----------------------------------------------------
    auto* status_cmd =
        app.add_subcommand("status", "Show index server status")
            ->alias("st");

    bool status_json = false;
    status_cmd->add_flag("-j,--json", status_json, "Output as JSON");

    bool status_verbose = false;
    status_cmd->add_flag("-v,--verbose", status_verbose,
                         "Show detailed status information");

    status_cmd->callback([&]() {
        std::exit(run_status(gflags, status_json, status_verbose));
    });

    // -- Server subcommand ----------------------------------------------------
    auto* server_cmd =
        app.add_subcommand("server", "Start persistent index server")
            ->alias("srv");

    // Command-local --daemon/--foreground (Go cmd/lci/main.go:801-811). When
    // both are passed, --foreground wins and we emit a stderr notice.
    bool server_daemon = false;
    server_cmd->add_flag("-d,--daemon", server_daemon,
                         "Run as daemon (background, detaches from terminal)");

    bool server_foreground = false;
    server_cmd->add_flag("--foreground", server_foreground,
                         "Force foreground operation (overrides --daemon; "
                         "for debugging)");

    bool server_json = false;
    server_cmd->add_flag("-j,--json", server_json,
                         "With --daemon: wait until the server listens and "
                         "print its endpoint as JSON");

    server_cmd->callback([&]() {
        std::exit(run_server(gflags, server_daemon, server_foreground,
                             server_json));
    });

    // -- Servers subcommand ---------------------------------------------------
    auto* servers_cmd = app.add_subcommand(
        "servers", "List every running index server for this user");

    bool servers_json = false;
    servers_cmd->add_flag("-j,--json", servers_json, "Output as JSON");

    servers_cmd->callback([&]() { std::exit(run_servers(servers_json)); });

    // -- Shutdown subcommand --------------------------------------------------
    auto* shutdown_cmd =
        app.add_subcommand("shutdown", "Shutdown the persistent index server")
            ->alias("stop");

    bool shutdown_force = false;
    shutdown_cmd->add_flag("-f,--force", shutdown_force,
                           "Force shutdown even if operations are in progress");

    bool shutdown_all = false;
    shutdown_cmd->add_flag("-a,--all", shutdown_all,
                           "Shut down every running server for this user, not "
                           "just the one for the current root");

    shutdown_cmd->callback([&]() {
        std::exit(shutdown_all ? run_shutdown_all(shutdown_force)
                               : run_shutdown(gflags, shutdown_force));
    });

    // -- MCP subcommand -------------------------------------------------------
    auto* mcp_cmd = app.add_subcommand(
        "mcp", "Start MCP (Model Context Protocol) server with stdio transport");

    std::string mcp_tools;
    auto* mcp_tools_opt = mcp_cmd->add_option(
        "--tools", mcp_tools,
        "Comma-separated tools to serve (e.g. search,callers,info); the "
        "session lists and calls only these. Omit to serve every tool");

    mcp_cmd->callback([&]() {
        McpOptions options;
        if (mcp_tools_opt->count() > 0) options.tools = mcp_tools;
        std::exit(run_mcp(gflags, options));
    });

    // -- Update subcommand ----------------------------------------------------
    auto* update_cmd = app.add_subcommand(
        "update", "Update lci to the latest release (self-update)");

    bool update_check = false;
    update_cmd->add_flag("--check", update_check,
                         "Report current vs latest version without installing");

    bool update_force = false;
    update_cmd->add_flag("-f,--force", update_force,
                         "Reinstall even when already up to date");

    std::string update_version;
    update_cmd->add_option("--version", update_version,
                           "Install a specific release version (e.g. 0.6.0) "
                           "instead of the latest");

    update_cmd->callback([&]() {
        std::exit(run_update(update_check, update_force, update_version));
    });

    // Helper: emit a real --test-run file list using the same FileScanner the
    // indexer would consume. Mirrors Go's `MasterIndex.TestRun` (which calls
    // `ListFiles`) — stdout: one path per line; stderr: "Total: N files
    // would be indexed". Replaces the prior stub that just printed
    // "Test run mode: would index from <root>" with no actual file list.
    auto run_test_run = [&]() -> int {
        lci::Config cfg;
        std::string err = load_config_with_overrides(gflags, cfg);
        if (!err.empty()) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        std::fprintf(stderr,
                     "Test run mode: showing files that would be indexed\n");
        // Same scanner the indexer pipeline uses, so the list reflects the
        // real include/exclude/root filters — not a parallel implementation.
        lci::FileScanner scanner(cfg);
        auto scan_result = scanner.scan();
        if (!scan_result.error.empty()) {
            std::fprintf(stderr, "Error: %s\n", scan_result.error.c_str());
            std::exit(1);
        }
        if (scan_result.skipped_files > 0) {
            std::fprintf(stderr,
                         "Warning: corpus budget reached — %d lower-priority "
                         "files would be skipped\n",
                         scan_result.skipped_files);
        }
        auto tasks = std::move(scan_result.tasks);
        // Sort by path for deterministic output (Karpathy rule 4) and to
        // match Go's `filepath.Walk` lexical order.
        std::sort(tasks.begin(), tasks.end(),
                  [](const lci::FileTask& a, const lci::FileTask& b) {
                      return a.path < b.path;
                  });
        for (const auto& task : tasks) {
            std::printf("%s\n", task.path.c_str());
        }
        std::fprintf(stderr,
                     "\nTotal: %zu files would be indexed\n", tasks.size());
        return 0;
    };

    // -- Def subcommand -------------------------------------------------------
    auto* def_cmd =
        app.add_subcommand("def", "Find symbol definition")
            ->alias("d");

    std::string def_symbol;
    def_cmd->add_option("symbol", def_symbol, "Symbol name")->required();

    int def_max = 100;
    def_cmd->add_option("-m,--max", def_max,
                        "Maximum definitions to list (default 100; the output "
                        "says how many more there are)")
        ->check(CLI::PositiveNumber);

    def_cmd->callback(
        [&]() { std::exit(run_def(gflags, def_symbol, def_max)); });

    // -- Refs subcommand ------------------------------------------------------
    auto* refs_cmd =
        app.add_subcommand("refs", "Find symbol references")
            ->alias("r");

    std::string refs_symbol;
    refs_cmd->add_option("symbol", refs_symbol, "Symbol name")->required();
    bool refs_json = false;
    refs_cmd->add_flag("--json", refs_json, "Output as JSON")->group("");
    bool refs_all = false;
    refs_cmd->add_flag("--all", refs_all,
                       "Include lexical-only matches (strings/comments/"
                       "docstrings) in a separate section");
    bool refs_count = false;
    refs_cmd->add_flag("--count", refs_count,
                       "Print a single total of code references "
                       "(unlike search/grep --count, which is per-file; "
                       "with --all: code + lexical)");
    bool refs_terse = false;
    refs_cmd->add_flag("--terse", refs_terse,
                       "One line per reference: path:line");
    int refs_max = 100;
    refs_cmd->add_option("-m,--max", refs_max,
                         "Maximum references to return (default 100; "
                         "output marks when the cap is hit)")
        ->check(CLI::PositiveNumber);

    refs_cmd->callback([&]() {
        std::exit(run_refs(gflags, refs_symbol, refs_json, refs_all,
                           refs_count, refs_terse, refs_max));
    });

    // -- Callers subcommand ---------------------------------------------------
    auto* callers_cmd = app.add_subcommand(
        "callers",
        "List functions that call a symbol (resolved call graph, "
        "grouped by caller; dynamic/unresolved sites listed separately)");

    std::string callers_symbol;
    callers_cmd->add_option("symbol", callers_symbol, "Symbol name")
        ->required();
    bool callers_json = false;
    callers_cmd->add_flag("--json", callers_json, "Output as JSON");
    int callers_max = 50;
    callers_cmd->add_option("-m,--max", callers_max,
                            "Maximum callers to show (default 50; "
                            "output marks when the cap is hit)")
        ->check(CLI::PositiveNumber);

    callers_cmd->callback([&]() {
        std::exit(run_callers(gflags, callers_symbol, callers_json,
                              callers_max));
    });

    // -- Tree subcommand ------------------------------------------------------
    auto* tree_cmd =
        app.add_subcommand("tree",
                           "Display function call hierarchy tree")
            ->alias("t");

    std::string tree_function;
    tree_cmd->add_option("function", tree_function, "Function name")
        ->required();

    int tree_max_depth = 5;
    tree_cmd->add_option("-d,--max-depth", tree_max_depth,
                         "Maximum recursion depth for call tree");

    bool tree_json = false;
    tree_cmd->add_flag("-j,--json", tree_json, "Output as JSON");

    bool tree_show_lines = true;
    tree_cmd->add_flag("--show-lines", tree_show_lines,
                       "Show line numbers for each call");

    bool tree_compact = false;
    tree_cmd->add_flag("--compact", tree_compact, "Use compact output format");

    std::string tree_exclude;
    tree_cmd->add_option("-e,--exclude", tree_exclude,
                         "Exclude files matching regex pattern");

    bool tree_agent = false;
    tree_cmd->add_flag("--agent", tree_agent,
                       "Output dense dependency data optimized for agents");

    bool tree_metrics = false;
    tree_cmd->add_flag("--metrics", tree_metrics,
                       "Show complexity metrics for each function");

    tree_cmd->callback([&]() {
        std::exit(run_tree(gflags, tree_function, tree_max_depth,
                           tree_show_lines, tree_compact, tree_json,
                           tree_agent, tree_metrics, tree_exclude));
    });

    // -- List subcommand ------------------------------------------------------
    auto* list_cmd =
        app.add_subcommand("list", "List files that would be indexed")
            ->alias("ls");

    bool list_verbose = false;
    list_cmd->add_flag("-v,--verbose", list_verbose,
                       "Show file details (size, priority)");

    bool list_left_out = false;
    list_cmd->add_flag("--left-out", list_left_out,
                       "List what a rule keeps out of the index, and which rule");

    list_cmd->callback([&]() {
        std::exit(run_list(gflags, list_verbose, list_left_out));
    });

    // -- Config subcommand ----------------------------------------------------
    auto* config_cmd = app.add_subcommand("config",
                                          "Configuration management commands");

    auto* config_init_cmd =
        config_cmd->add_subcommand("init",
                                   "Initialize configuration file (.lci.kdl)")
            ->alias("i");

    std::string config_init_format = "kdl";
    config_init_cmd->add_option("-f,--format", config_init_format,
                                "Output format: kdl");

    std::string config_init_output;
    config_init_cmd->add_option("-o,--output", config_init_output,
                                "Output file path");

    bool config_init_force = false;
    config_init_cmd->add_flag("--force", config_init_force,
                              "Overwrite existing configuration file");

    bool config_init_minimal = false;
    config_init_cmd->add_flag("--minimal", config_init_minimal,
                              "Generate minimal config");

    config_init_cmd->callback([&]() {
        std::exit(run_config_init(gflags, config_init_format,
                                  config_init_output, config_init_force,
                                  config_init_minimal));
    });

    auto* config_show_cmd =
        config_cmd->add_subcommand("show", "Show current configuration values")
            ->alias("s");

    std::string config_show_format = "table";
    config_show_cmd->add_option("-f,--format", config_show_format,
                                "Output format: table, json");

    config_show_cmd->callback([&]() {
        std::exit(run_config_show(gflags, config_show_format));
    });

    auto* config_validate_cmd =
        config_cmd
            ->add_subcommand("validate", "Validate configuration file")
            ->alias("v");

    config_validate_cmd->callback([&]() {
        std::exit(run_config_validate(gflags));
    });

    // -- Debug subcommand -----------------------------------------------------
    auto* debug_cmd =
        app.add_subcommand(
               "debug",
               "Debug and diagnostic tools for symbol linking system")
            ->alias("dbg");

    auto* debug_info_cmd =
        debug_cmd
            ->add_subcommand("info", "Show comprehensive debug information")
            ->alias("i");

    bool debug_info_verbose = false;
    debug_info_cmd->add_flag("-v,--verbose", debug_info_verbose,
                             "Enable verbose debug output");

    bool debug_info_incremental = false;
    debug_info_cmd->add_flag("--incremental,--inc", debug_info_incremental,
                             "Show incremental-index introspection "
                             "(falls back to full scan with notice when "
                             "no snapshot is available)");

    debug_info_cmd->callback([&]() {
        std::exit(run_debug_info(gflags, debug_info_verbose,
                                 debug_info_incremental));
    });

    auto* debug_validate_cmd =
        debug_cmd->add_subcommand(
            "validate", "Check that the running server's index is consistent")
            ->alias("v");

    bool debug_validate_incremental = false;
    debug_validate_cmd->add_flag("--incremental,--inc",
                                 debug_validate_incremental,
                                 "Not supported: the whole index is checked");

    debug_validate_cmd->callback([&]() {
        std::exit(run_debug_validate(gflags, debug_validate_incremental));
    });

    auto* debug_export_cmd =
        debug_cmd
            ->add_subcommand("export", "Export debug information to JSON")
            ->alias("e");

    std::string debug_export_output = "debug-info.json";
    debug_export_cmd->add_option("-o,--output", debug_export_output,
                                 "Output file for exported debug information");

    bool debug_export_verbose = false;
    debug_export_cmd->add_flag("-v,--verbose", debug_export_verbose,
                               "Show export preview");

    bool debug_export_incremental = false;
    debug_export_cmd->add_flag("--incremental,--inc",
                               debug_export_incremental,
                               "Export the incremental-index delta instead "
                               "of the full snapshot");

    debug_export_cmd->callback([&]() {
        std::exit(run_debug_export(gflags, debug_export_output,
                                   debug_export_verbose,
                                   debug_export_incremental));
    });

    auto* debug_memprofile_cmd =
        debug_cmd
            ->add_subcommand("memprofile",
                             "Index one file at a time, flag files whose "
                             "RSS delta balloons past size-relative and "
                             "absolute thresholds")
            ->alias("mem");

    MemprofileOptions memprofile_opts;
    debug_memprofile_cmd->add_option(
        "--ratio", memprofile_opts.flag_ratio,
        "Flag when rss delta exceeds this multiple of file size");
    debug_memprofile_cmd->add_option(
        "--floor-mb", memprofile_opts.flag_floor_mb,
        "Flag only when rss delta also exceeds this absolute floor (MB)");
    debug_memprofile_cmd->add_option(
        "--top", memprofile_opts.top,
        "How many top offenders to print in the summary");

    debug_memprofile_cmd->callback([&]() {
        std::exit(run_debug_memprofile(gflags, memprofile_opts));
    });

    // -- Git-analyze subcommand -----------------------------------------------
    auto* ga_cmd =
        app.add_subcommand("git-analyze",
                           "Analyze git changes for duplicates and naming")
            ->alias("ga");

    std::string ga_scope = "staged";
    ga_cmd->add_option("-s,--scope", ga_scope,
                       "What to analyze: staged, wip, commit, range");

    std::string ga_base;
    ga_cmd->add_option("-b,--base", ga_base,
                       "Base reference for comparison");

    std::string ga_target;
    ga_cmd->add_option("-t,--target", ga_target,
                       "Target reference for range scope");

    std::vector<std::string> ga_focus;
    ga_cmd->add_option("-f,--focus", ga_focus,
                       "Focus analysis: duplicates, naming, metrics, words "
                       "(names against the project's dictionary)");

    double ga_threshold = 0.8;
    ga_cmd->add_option("--threshold", ga_threshold,
                       "Similarity threshold (0.0-1.0)");

    int ga_max_findings = 20;
    ga_cmd->add_option("-m,--max-findings", ga_max_findings,
                       "Maximum findings per category");

    bool ga_json = false;
    ga_cmd->add_flag("-j,--json", ga_json, "Output as JSON");

    ga_cmd->callback([&]() {
        std::exit(run_git_analyze(gflags, ga_scope, ga_base, ga_target,
                                  ga_focus, ga_threshold, ga_max_findings,
                                  ga_json));
    });

    // -- Symbols subcommand ---------------------------------------------------
    auto* sym_cmd =
        app.add_subcommand("symbols",
                           "List and filter symbols in the index")
            ->alias("sym");

    std::string sym_kind = "all";
    sym_cmd->add_option("-k,--kind", sym_kind,
                        "Symbol kinds, comma-separated: func, method, type "
                        "(every kind of type), class, struct, interface, "
                        "enum, variable, constant, field, property, "
                        "constructor, namespace, ... or all");

    bool sym_exported = false;
    sym_cmd->add_flag("--exported", sym_exported,
                      "Show only exported symbols");

    std::string sym_file;
    sym_cmd->add_option("-f,--file", sym_file,
                        "Glob pattern for file path filter");

    std::string sym_name;
    sym_cmd->add_option("-n,--name", sym_name,
                        "Substring filter on symbol name");

    std::string sym_receiver;
    sym_cmd->add_option("--receiver", sym_receiver,
                        "Filter methods by receiver type");

    int sym_min_complexity = 0;
    sym_cmd->add_option("--min-complexity", sym_min_complexity,
                        "Minimum cyclomatic complexity");

    int sym_max_complexity = 0;
    sym_cmd->add_option("--max-complexity", sym_max_complexity,
                        "Maximum cyclomatic complexity");

    std::string sym_sort = "name";
    sym_cmd->add_option("-s,--sort", sym_sort,
                        "Sort by: name, complexity, refs, line, params");

    int sym_max = 50;
    sym_cmd->add_option("-m,--max", sym_max, "Maximum results");

    std::string sym_levels;
    sym_cmd->add_option("--levels", sym_levels, kLevelsHelp);

    bool sym_json = false;
    sym_cmd->add_flag("-j,--json", sym_json, "Output as JSON");

    sym_cmd->callback([&]() {
        std::exit(run_symbols(gflags, sym_kind, sym_exported, sym_file,
                              sym_name, sym_receiver, sym_min_complexity,
                              sym_max_complexity, sym_sort, sym_max,
                              sym_levels, sym_json));
    });

    // -- Inspect subcommand ---------------------------------------------------
    auto* insp_cmd =
        app.add_subcommand("inspect", "Deep inspect a symbol by name or ID")
            ->alias("insp");

    std::string insp_name;
    insp_cmd->add_option("name", insp_name, "Symbol name")->required();

    std::string insp_type;
    insp_cmd->add_option("--type", insp_type,
                         "Symbol type to disambiguate");

    std::string insp_file;
    insp_cmd->add_option("-f,--file", insp_file,
                         "File path pattern to disambiguate");

    std::string insp_levels;
    insp_cmd->add_option("--levels,--include", insp_levels, kLevelsHelp);

    bool insp_json = false;
    insp_cmd->add_flag("-j,--json", insp_json, "Output as JSON");

    insp_cmd->callback([&]() {
        std::exit(run_inspect(gflags, insp_name, insp_type, insp_file,
                              insp_levels, insp_json));
    });

    // -- Show subcommand ------------------------------------------------------
    auto* show_cmd = app.add_subcommand(
        "show", "Print the whole code of functions and types, by name");

    std::vector<std::string> show_targets;
    show_cmd
        ->add_option("target", show_targets,
                     "Name, Type.Name, File.cs:Name or File.cs:120-180; "
                     "several with commas or spaces")
        ->required();

    int show_max_lines = lci::kShowMaxLines;
    show_cmd
        ->add_option("--max-lines", show_max_lines,
                     "Most lines for one target; a longer one answers with "
                     "its head and an outline of the rest")
        ->check(CLI::PositiveNumber)
        ->capture_default_str();

    std::string show_at;
    show_cmd->add_option("--at", show_at, kAtHelp)->check(names_a_ref);

    std::string show_levels;
    show_cmd->add_option("--levels", show_levels,
                         "Print these of each target instead of its code: "
                         "tags, name, signature, summary, body, parent, "
                         "related, meta, or all (every one but body)");

    bool show_json = false;
    show_cmd->add_flag("-j,--json", show_json, "Output as JSON");

    show_cmd->callback([&]() {
        std::exit(run_show(gflags, show_targets, show_max_lines, show_at,
                            show_levels, show_json));
    });

    // -- Dict subcommand ------------------------------------------------------
    auto* dict_cmd = app.add_subcommand(
        "dict",
        "Say what this project calls something: its term, the words its names "
        "use, and the elements meant");

    std::vector<std::string> dict_words;
    dict_cmd->add_option("word", dict_words, "One word or several")
        ->required();

    int dict_max = lci::kElementsShown;
    dict_cmd->add_option("-n,--max", dict_max, "Most elements to name")
        ->check(CLI::Range(0, 100))
        ->capture_default_str();

    std::string dict_at;
    dict_cmd->add_option("--at", dict_at, kAtHelp)->check(names_a_ref);

    std::string dict_levels;
    dict_cmd->add_option("--levels", dict_levels, kLevelsHelp);

    bool dict_json = false;
    dict_cmd->add_flag("-j,--json", dict_json, "Output as JSON");

    dict_cmd->callback([&]() {
        std::string question;
        for (const auto& word : dict_words) {
            if (!question.empty()) question += ' ';
            question += word;
        }
        std::exit(run_dict(gflags, question, dict_max, dict_at, dict_levels,
                           dict_json));
    });

    // -- Name-check subcommand ------------------------------------------------
    auto* name_cmd = app.add_subcommand(
        "name-check",
        "Check a name against the project's own words before you use it; exit "
        "code 1 means a finding");

    std::string checked_name;
    name_cmd->add_option("name", checked_name, "The name")->required();

    std::string name_kind;
    name_cmd->add_option("--kind", name_kind,
                         "What it is for: function, method, class, ...");

    std::string name_file;
    name_cmd->add_option("--file", name_file, "The file it is for");

    int name_max = 5;
    name_cmd->add_option("-n,--max", name_max, "Most elements to name")
        ->check(CLI::Range(0, 100))
        ->capture_default_str();

    std::string name_levels;
    name_cmd->add_option("--levels", name_levels, kLevelsHelp);

    bool name_json = false;
    name_cmd->add_flag("-j,--json", name_json, "Output as JSON");

    name_cmd->callback([&]() {
        std::exit(run_name_check(gflags, checked_name, name_kind, name_file,
                                 name_max, name_levels, name_json));
    });

    // -- Changed subcommand ---------------------------------------------------
    auto* changed_cmd = app.add_subcommand(
        "changed", "List the functions that changed between two commits");
    std::string changed_range;
    changed_cmd
        ->add_option("range", changed_range,
                     "BASE..HEAD, BASE...HEAD (since HEAD left BASE), or BASE "
                     "alone for what changed since then")
        ->required();
    bool changed_json = false;
    changed_cmd->add_flag("-j,--json", changed_json, "Output as JSON");
    changed_cmd->callback([&]() {
        std::exit(run_changed(gflags, changed_range, changed_json));
    });

    // -- Hook subcommand ------------------------------------------------------
    auto* hook_cmd = app.add_subcommand(
        "hook", "Answer a hook event of Claude Code, read from stdin");
    hook_cmd->require_subcommand(1);
    hook_cmd
        ->add_subcommand("posttooluse",
                         "Replace the print of a large code file by its "
                         "outline; prints nothing when in doubt")
        ->callback([] { std::exit(run_hook_posttooluse()); });

    // -- Browse subcommand ----------------------------------------------------
    auto* browse_cmd =
        app.add_subcommand("browse",
                           "Browse all symbols in a file (outline view)")
            ->alias("br");

    std::string browse_file;
    browse_cmd->add_option("file", browse_file, "File path")->required();

    std::string browse_at;
    browse_cmd->add_option("--at", browse_at, kAtHelp)->check(names_a_ref);

    std::string browse_kind;
    browse_cmd->add_option("-k,--kind", browse_kind,
                           "Filter by symbol kinds");

    bool browse_exported = false;
    browse_cmd->add_flag("--exported", browse_exported,
                         "Show only exported symbols");

    std::string browse_sort = "line";
    browse_cmd->add_option("-s,--sort", browse_sort,
                           "Sort by: line, name, type, complexity, refs");

    int browse_max = 100;
    browse_cmd
        ->add_option("-m,--max", browse_max,
                     "Maximum symbols listed; the answer says how many are "
                     "left out")
        ->check(CLI::PositiveNumber)
        ->capture_default_str();

    bool browse_locals = false;
    browse_cmd->add_flag("--locals", browse_locals,
                         "Include variables and parameters inside functions");

    bool browse_imports = false;
    browse_cmd->add_flag("--imports", browse_imports, "Show import list");

    bool browse_stats = false;
    browse_cmd->add_flag("--stats", browse_stats,
                         "Show file-level statistics");

    std::string browse_levels;
    browse_cmd->add_option("--levels", browse_levels, kLevelsHelp);

    bool browse_json = false;
    browse_cmd->add_flag("-j,--json", browse_json, "Output as JSON");

    browse_cmd->callback([&]() {
        std::exit(run_browse(gflags, browse_file, browse_at, browse_kind,
                             browse_exported, browse_sort, browse_max,
                             browse_locals, browse_imports, browse_stats,
                             browse_levels, browse_json));
    });

    // -- Context subcommand ---------------------------------------------------
    // Save and load manifests through the persistent index server's MCP
    // `context` tool (POST /mcp bridge). The CLI only expands arguments and
    // forwards them; manifest parsing, hydration, persistence and token
    // accounting stay in the MCP handlers.
    auto* context_cmd = app.add_subcommand(
        "context", "Save and load context manifests via the index server");

    auto* context_save_cmd =
        context_cmd->add_subcommand("save", "Save a context manifest");

    std::string context_task;
    context_save_cmd->add_option("--task", context_task,
                                 "Task description/directive for the manifest")
        ->required();

    std::vector<std::string> context_ref_json;
    context_save_cmd->add_option(
        "--ref-json", context_ref_json,
        "Compact reference object as JSON (repeatable; authoritative for "
        "qualified symbols and colon-containing paths)");

    std::vector<std::string> context_refs;
    context_save_cmd->add_option(
        "--ref", context_refs,
        "path:symbol:role shorthand (three non-empty fields only; use "
        "--ref-json for namespace::name or colon-containing paths)");

    std::string context_output;
    context_save_cmd->add_option("-o,--output", context_output,
                                 "Manifest output path (must resolve inside "
                                 "the project root)")
        ->required();

    context_save_cmd->callback([&]() {
        ContextSaveOptions options;
        options.task = context_task;
        options.ref_json = context_ref_json;
        options.ref_shorthand = context_refs;
        options.output = context_output;
        std::exit(run_context_save(gflags, options));
    });

    auto* context_load_cmd =
        context_cmd->add_subcommand("load", "Hydrate a context manifest");

    std::string context_path;
    context_load_cmd
        ->add_option("path", context_path,
                     "Manifest path (resolved inside the project root)")
        ->required();

    int context_max_tokens = 8000;
    context_load_cmd
        ->add_option("--max-tokens", context_max_tokens,
                     "Approximate token budget for hydrated context "
                     "(default 8000)")
        ->check(CLI::PositiveNumber);

    context_load_cmd->callback([&]() {
        ContextLoadOptions options;
        options.path = context_path;
        options.max_tokens = context_max_tokens;
        std::exit(run_context_load(gflags, options));
    });

    // -- Default action: search or MCP auto-detect ----------------------------
    app.callback([&]() {
        if (app.get_subcommands().empty() ||
            app.get_subcommands().front()->get_name().empty()) {
            if (gflags.test_run) {
                std::exit(run_test_run());
            }

            if (is_mcp_mode()) {
                std::exit(run_mcp(gflags, McpOptions{}));
            }
        }
    });

    // -- Global CPU/memory profiling --------------------------------------
    //
    // gperftools profilers are started BEFORE parse() because CLI11 invokes
    // subcommand callbacks inside parse() and most callbacks call std::exit()
    // (matching Go's `os.Exit(1)` on error). If we wait until after parse,
    // the profiler never gets a chance to start.
    //
    // We don't have CLI11's parsed values yet at this point, so we scan argv
    // directly for the two profile flags. Side note: a full pre-pass would
    // be fragile (we'd be reimplementing CLI11's parser); a targeted scan
    // for two specific long-only flags is cheap and correct. The flags are
    // hidden (`->group("")`) and never exposed in --help — only users who
    // explicitly need profiling reach for them.
    //
    // Fails FAST (non-zero exit, clear error) when gperftools is missing —
    // per Karpathy rule 6, no silent no-op for a flag the user explicitly
    // set.
    // Both spellings CLI11 itself accepts have to be recognized here:
    // scanning only for the space-separated form meant `--profile-cpu=PATH`
    // parsed cleanly and then silently never profiled.
    std::string cpu_profile_path_arg;
    std::string mem_profile_path_arg;
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        std::string* dst = nullptr;
        if (a.starts_with("--profile-cpu")) {
            dst = &cpu_profile_path_arg;
            a.remove_prefix(std::string_view("--profile-cpu").size());
        } else if (a.starts_with("--profile-memory")) {
            dst = &mem_profile_path_arg;
            a.remove_prefix(std::string_view("--profile-memory").size());
        }
        if (dst == nullptr) continue;

        if (a.empty()) {
            if (i + 1 < argc) *dst = argv[i + 1];  // --profile-cpu PATH
        } else if (a.front() == '=') {
            *dst = std::string(a.substr(1));       // --profile-cpu=PATH
        }
        // Anything else is a different flag that merely shares the prefix.
    }
    // Static storage so guard destructors run via atexit — every subcommand
    // callback below ends with std::exit(), which DOES invoke atexit handlers
    // but does NOT unwind the stack (no automatic destructors). Putting the
    // guards in static storage and registering an explicit atexit that resets
    // them gives us a deterministic flush on every exit path.
    static lci::cli::ProfilerGuard cpu_guard;
    static lci::cli::ProfilerGuard mem_guard;
    if (!cpu_profile_path_arg.empty() || !mem_profile_path_arg.empty()) {
        std::string err;
        cpu_guard = lci::cli::start_cpu_profile(cpu_profile_path_arg, err);
        if (!err.empty()) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        mem_guard = lci::cli::start_memory_profile(mem_profile_path_arg, err);
        if (!err.empty()) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        std::atexit([]() {
            // Reset via move-assign of a default-constructed guard, which
            // triggers ~ProfilerGuard on the held state (Stop+flush). Safe
            // to call multiple times; the second call is a no-op because
            // the guards are already Inactive after the first reset.
            cpu_guard = lci::cli::ProfilerGuard{};
            mem_guard = lci::cli::ProfilerGuard{};
        });
    }

    // Global options (-r/--root, -c/--config, --include, --exclude) are
    // accepted AFTER the subcommand too: `lci search foo -r .` is the
    // documented invocation shape (.claude/rules/test-iteration-discipline.md)
    // and the natural one to type. Without fallthrough, CLI11 rejects the
    // trailing global option with "argument was not expected". Dash-prefixed
    // options are never swallowed by greedy positionals (CLI11 does not
    // assign dash-prefixed tokens to positionals — arrow content like
    // '->next' reaches positionals only via the kArrowEscape rewrite above),
    // so this only widens acceptance.
    // Walk the whole subcommand tree, not just the top level: `config show`
    // is nested, and without fallthrough on `show` itself CLI11 rejects
    // `lci config show -r <dir>` with "argument was not expected".
    const std::function<void(CLI::App*)> set_fallthrough =
        [&set_fallthrough](CLI::App* cmd) {
            cmd->fallthrough();
            for (auto* nested : cmd->get_subcommands({})) {
                set_fallthrough(nested);
            }
        };
    for (auto* sub : app.get_subcommands({})) {
        set_fallthrough(sub);
    }

    // Set last: a subcommand takes over the footer that is there when it is added.
    app.footer(
        "What to run for which question: "
        "https://github.com/standardbeagle/lci-cpp/blob/main/docs/I-WANT-TO.md");

    // Manual parse + exit-code remap. CLI11's default `ExtrasError` exit
    // is 109; Go's urfave/cli exits 1 on `flag provided but not defined`
    // (see `lci search --enhanced add` against the Go reference binary).
    // Match Go by collapsing every CLI parse failure to exit 1 — keeps
    // shell pipelines that branch on non-zero behaving identically across
    // the two binaries, and matches `if err != nil { os.Exit(1) }` shape.
    try {
        // CLI11's vector overload consumes from the back: args go in
        // reversed, mirroring parse_char_t (program name excluded).
        std::vector<std::string> args;
        args.reserve(static_cast<std::size_t>(argc) - 1);
        for (int i = argc - 1; i > 0; --i) args.emplace_back(argv[i]);
        escape_arrow_tokens(args);
        app.parse(std::move(args));
    } catch (const CLI::ParseError& e) {
        int rc = app.exit(e);
        return rc == 0 ? 0 : 1;
    } catch (const std::exception& e) {
        // Subcommand callbacks run inside parse(). A fail-fast throw from
        // one (e.g. no private runtime directory) is a reported error with
        // exit 1, not std::terminate's abort and core dump.
        std::cerr << "Error: " << e.what() << '\n';
        return 1;
    }

    // cpu_guard / mem_guard destruct on return, flushing the profile.
    return 0;
}
