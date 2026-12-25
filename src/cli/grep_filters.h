// Internal helpers for `lci grep` filter flags. Exposed via this header so
// unit tests in tests/cli_test.cpp can exercise the pure logic without going
// through the full CLI/server pipeline. Not part of the public API.
//
// Two filters are exposed:
//
//   - `path_is_test(path)` — Returns true if the path matches any test-file
//     convention (`_test.`, `.test.`, `.spec.`, `test_*`, trailing `Test`/
//     `Tests` suffix, or a `tests/` / `test/` directory component).
//
//   - `apply_exclude_tests`, `apply_exclude_comments`, `widen_context_blocks`
//     — JSON transforms over the server's `results` array. Pure functions
//     modulo filesystem reads (the comment/context filters open files
//     referenced by `path` to inspect line text).

#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>
#include <re2/re2.h>

namespace lci {
namespace cli {
namespace grep_filters {

/// Returns true if `path` looks like a test file. Recognizes the basename
/// patterns handled by `lci::is_test_file` (`_test.`, `.test.`, `.spec.`,
/// `test_*`) plus the trailing `Test`/`Tests` suffix used by GoogleTest-style
/// C++ files (`FooTest.cpp`, `FooTests.cpp`), and any path that has a
/// `tests/` or `test/` directory component. Paths in lci's pipeline are
/// normalized to forward slashes.
bool path_is_test(std::string_view path);

/// Filters out result rows whose path matches `path_is_test()`. Stable order
/// (preserves the input array's ordering for non-dropped rows).
nlohmann::json apply_exclude_tests(nlohmann::json results);

/// Filters out result rows whose match line looks like it lives inside a
/// comment. Reads the match line from the embedded `context` block when
/// possible, falling back to a disk read of `path:line`. Stable order.
nlohmann::json apply_exclude_comments(nlohmann::json results);

/// Replaces each result's `context` block with one that spans
/// `[line - context_lines, line + context_lines]` read fresh from disk.
/// Pass-through when `context_lines <= 0`.
nlohmann::json widen_context_blocks(nlohmann::json results, int context_lines);

/// Literal seeds for the regex fast path: EVERY literal run of >=3 chars in
/// the pattern, deduplicated, in appearance order. The former single
/// longest-run seed was blind to alternation — for
/// `\b(?:panic|unreachable|todo|unimplemented)!\s*\(` it seeded only
/// "unimplemented", so every `panic!` site was silently absent from the
/// result set (measured: 1 of 1203 real sites on a fixture; the pattern is
/// err-lookup's production Rust detector). Seeding the union of all runs
/// keeps every row containing ANY run; the RE2 row filter then decides.
/// Still heuristic for patterns whose only runs are optional (`x(?:abc)?`),
/// which can match text containing no run at all — same bound as before,
/// now over a strictly larger row set.
std::vector<std::string> regex_literal_seeds(const std::string& pattern,
                                             bool case_insensitive);

/// True iff every match of `pattern` necessarily contains a >=3-char literal
/// run that regex_literal_seeds banks — i.e. the trigram-seeded fast path
/// cannot silently miss a match. False for any alternation branch without a
/// seedable literal (`foobar|ab`), for pure-meta patterns, and on any
/// construct the analysis is unsure about (conservative: the cost of false
/// is a full scan; the cost of a wrong true is a silently dropped branch).
bool regex_every_match_has_seed(std::string_view pattern,
                                bool case_insensitive);

/// Resolves the trailing `lci grep/search <path>...` positionals to the
/// ROOT-relative form the index matches against. Each token is interpreted as
/// absolute or relative to `cwd`, then expressed relative to `root`. Purely
/// lexical (no disk access). A token that escapes `root` is returned
/// unchanged so the server-side index-membership check can reject it loudly.
std::vector<std::string> resolve_scope_paths(
    const std::vector<std::string>& paths, const std::string& root,
    const std::string& cwd);


// Row-level result transforms and file/path utilities shared by run_search /
// run_grep after the per-command split (search.cpp / grep.cpp). Same
// test-visibility rationale as the filters above.
std::string to_relative_display_path(const std::string& path);
std::string read_line_from_file(const std::string& path, int line_number);
std::string read_match_line(const nlohmann::json& result,
                            const std::string& path, int line_no);
/// Whether a line (without its line ending) matches.
using LineMatcher = std::function<bool(std::string_view)>;
/// `regex` is the compiled pattern of a regex search, which must outlive the
/// matcher, and null for a literal one. A regex search must not be judged by
/// its patterns' text or by the literal seeds it was looked up with.
LineMatcher line_matcher(std::vector<std::string> patterns,
                         bool case_insensitive, const RE2* regex);
/// One row per line that does not match, for every file in `results`.
/// `max_rows` (0 = no limit) ends the work once that many rows are found.
nlohmann::json invert_match_rows(const nlohmann::json& results,
                                 const LineMatcher& line_matches,
                                 int max_count_per_file, size_t max_rows = 0);
/// `regex` as for line_matcher.
nlohmann::json apply_word_boundary(nlohmann::json results,
                                   const std::vector<std::string>& patterns,
                                   bool case_insensitive,
                                   const RE2* regex = nullptr);
/// "invalid --exclude regex '<p>': <reason>" (or --include) for the first
/// pattern RE2 cannot compile; empty when both compile or are empty.
/// Commands call it before searching so a bad filter fails the command
/// instead of reaching apply_path_filters.
std::string path_filter_error(const std::string& exclude_pattern,
                              const std::string& include_pattern);
/// Throws std::invalid_argument (message from path_filter_error) on a
/// pattern that does not compile: an ignored filter would return every row.
nlohmann::json apply_path_filters(nlohmann::json results,
                                  const std::string& exclude_pattern,
                                  const std::string& include_pattern);
nlohmann::json strip_object_ids(nlohmann::json results);
nlohmann::json apply_max_count_per_file(nlohmann::json results,
                                        int max_count_per_file);
nlohmann::json count_per_file_rows(const nlohmann::json& results);
nlohmann::json files_with_matches_rows(const nlohmann::json& results);
nlohmann::json regex_filter_results(nlohmann::json results, const RE2& re);
/// `line` without its line ending, so a regex's `$` holds on CRLF files too.
std::string_view without_line_ending(std::string_view line);

/// Splits a bare top-level alternation of PURE literals ("a|b|c") into its
/// branches, so `lci search "FileWatcher|DebouncedRebuilder"` (no --regex)
/// ORs the names through the literal fast path instead of searching for the
/// pipe byte verbatim and silently matching nothing. Returns empty — caller
/// keeps the pattern as one literal — unless there are >=2 branches, every
/// branch is non-empty, and no branch carries regex metacharacters
/// (`\ . * + ? ( ) [ ] { } ^ $`): those patterns are --regex territory and
/// splitting them would change semantics.
std::vector<std::string> split_literal_alternation(std::string_view pattern);

/// Groups server result rows by `path` (first-appearance order). Each group:
///   { path, count, lines: [sorted deduped line numbers],
///     terms: { query_term: count, ... } }
/// Term attribution compares each row's `match` text to the query terms
/// (case-folded when `case_insensitive`); rows whose match equals no term
/// still count in `count`/`lines` but appear under no term key. Post-filter
/// over an already-capped row set (<= max_results) — not a hot path.
nlohmann::json group_rows_by_file(const nlohmann::json& results,
                                  const std::vector<std::string>& terms,
                                  bool case_insensitive);

}  // namespace grep_filters
}  // namespace cli
}  // namespace lci
