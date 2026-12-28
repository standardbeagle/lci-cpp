// Implementation of the grep-compatible filter/transform helpers declared in
// grep_filters.h. Split out of search.cpp (deep-modules campaign): this file
// owns row-level result shaping; search.cpp/grep.cpp own orchestration.

#include "grep_filters.h"

#include <lci/cli/column.h>
#include <lci/core/mmap.h>
#include <lci/language_map.h>
#include <lci/search/search_options.h>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace lci {
namespace cli {
namespace grep_filters {

std::string to_relative_display_path(const std::string& path) {
    std::error_code cwd_ec;
    auto cwd = std::filesystem::current_path(cwd_ec);
    if (cwd_ec || path.empty()) {
        return path;
    }

    std::error_code rel_ec;
    auto rel = std::filesystem::relative(path, cwd, rel_ec);
    if (!rel_ec && !rel.empty() && rel.string().find("..") == std::string::npos) {
        return rel.string();
    }
    return path;
}

std::string read_line_from_file(const std::string& path, int line_number) {
    if (line_number <= 0 || path.empty()) {
        return {};
    }

    std::ifstream in(path);
    if (!in) {
        return {};
    }

    std::string line;
    for (int current = 1; current <= line_number; ++current) {
        if (!std::getline(in, line)) {
            return {};
        }
    }
    return line;
}

// -- Grep-compatible filter helpers ------------------------------------------
//
// These helpers reshape the raw `results` array returned by the server into
// the four output modes used by the new flags. They share a few invariants:
//
//   - Each entry in `results` is the JSON object emitted by the server's
//     /search endpoint: it has at least `path` and `line` populated.
//   - Operations that need full-file content (--invert-match) read from disk
//     using the absolute `path` field. The server doesn't expose the file
//     buffer over the wire, so reading directly is the simplest correct
//     approach and matches what Go's `displayGrepResults` ends up doing for
//     the few callers that bypass the indexer.

/// Lowercases an ASCII string in place; non-ASCII bytes pass through.
std::string ascii_lower(std::string_view s) {
    std::string out;
    out.resize(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

/// Returns true if `haystack` contains any of `patterns`. When `patterns` is
/// empty, the function returns false (callers should branch on that case).
bool any_pattern_matches(std::string_view haystack,
                         const std::vector<std::string>& patterns,
                         bool case_insensitive) {
    if (patterns.empty()) return false;
    if (case_insensitive) {
        std::string lower = ascii_lower(haystack);
        for (const auto& p : patterns) {
            std::string lp = ascii_lower(p);
            if (!lp.empty() && lower.find(lp) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
    for (const auto& p : patterns) {
        if (!p.empty() && haystack.find(p) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

LineMatcher line_matcher(std::vector<std::string> patterns,
                         bool case_insensitive, const RE2* regex) {
    if (regex != nullptr) {
        return [regex](std::string_view line) {
            return RE2::PartialMatch(
                re2::StringPiece(line.data(), line.size()), *regex);
        };
    }
    return [patterns = std::move(patterns),
            case_insensitive](std::string_view line) {
        return any_pattern_matches(line, patterns, case_insensitive);
    };
}

/// Iterates files in `results` (preserving first-seen order) and produces a
/// new array of synthetic "non-match" rows for invert-match mode.
///
/// A row is shaped like the regular grep result: `path`, `line`,
/// `column=kColumnUnknown` (an inverted line has no match position),
/// `match` (the raw line text), and a one-line `context` block. This keeps
/// downstream JSON consumers (`--json`) and text formatters happy without
/// special-casing the inverted output.
nlohmann::json invert_match_rows(const nlohmann::json& results,
                                 const LineMatcher& line_matches,
                                 int max_count_per_file, size_t max_rows) {
    // Preserve file-ordering as it appeared in `results` so output is stable
    // across runs and matches the natural ordering callers expect.
    std::vector<std::string> ordered_paths;
    std::set<std::string> seen;
    for (const auto& r : results) {
        std::string p = r.value("path", "");
        if (p.empty() || seen.contains(p)) continue;
        seen.insert(p);
        ordered_paths.push_back(p);
    }

    nlohmann::json inverted = nlohmann::json::array();
    for (const auto& path : ordered_paths) {
        if (max_rows > 0 && inverted.size() >= max_rows) break;
        std::ifstream in(path);
        if (!in) continue;

        std::string line;
        int line_no = 0;
        int kept = 0;
        while (std::getline(in, line)) {
            ++line_no;
            line.resize(without_line_ending(line).size());
            if (line_matches(line)) {
                continue;  // line matched -> excluded from invert output
            }
            nlohmann::json r;
            r["path"] = path;
            r["line"] = line_no;
            r["column"] = kColumnUnknown;
            r["match"] = line;
            nlohmann::json ctx;
            ctx["block_type"] = "lines";
            ctx["start_line"] = line_no;
            ctx["end_line"] = line_no;
            ctx["is_complete"] = true;
            ctx["lines"] = nlohmann::json::array({line});
            ctx["matched_lines"] = nlohmann::json::array({line_no});
            ctx["match_count"] = 1;
            r["context"] = ctx;
            inverted.push_back(std::move(r));
            ++kept;

            if ((max_count_per_file > 0 && kept >= max_count_per_file) ||
                (max_rows > 0 && inverted.size() >= max_rows)) {
                break;
            }
        }
    }
    return inverted;
}

// Forward decl: defined later in this same anon namespace. Needed because
// apply_word_boundary lands above it in source order.
std::string read_match_line(const nlohmann::json& result,
                            const std::string& path, int line_no);

/// Returns true if byte `c` is a word character (alphanumeric or underscore).
/// Mirrors Go's `\b` semantics in `regexp` package — \w = [A-Za-z0-9_].
bool is_word_byte(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/// Returns true if the match at `[col_start, col_end)` (0-based half-open
/// byte offsets) is surrounded by word boundaries — the byte before the match
/// is non-word (or out of range), and the byte at `col_end` is non-word (or
/// out of range). Byte-level, no regex.
bool match_at_word_boundary(std::string_view line, size_t col_start,
                            size_t col_end) {
    if (col_end > line.size() || col_start >= col_end) return false;
    bool left_ok = (col_start == 0) ||
                   !is_word_byte(static_cast<unsigned char>(line[col_start - 1]));
    bool right_ok = (col_end == line.size()) ||
                    !is_word_byte(static_cast<unsigned char>(line[col_end]));
    return left_ok && right_ok;
}

/// Filters `results` to keep only rows whose match on the matched line is
/// bounded by word boundaries on both sides. `column` follows the one column
/// contract (lci/cli/column.h): 0-based byte offset, kColumnUnknown when the
/// engine recorded no position. Pattern length is
/// taken from the row's `match` field when present, falling back to looking
/// for `pattern` on the matched line.
///
/// The engine records the first match of a line only, and that one may stand
/// inside a word while a later one, or one of another pattern, is a word of its
/// own: `foobar = foo` for `-w foo`, `foobar bar` for `-w "foo|bar"`.
nlohmann::json apply_word_boundary(nlohmann::json results,
                                   const std::vector<std::string>& patterns,
                                   bool case_insensitive, const RE2* regex) {
    // The boundaries are part of the expression, so that RE2 tries the other
    // ways to match at one place too: `foo|foobar` on `foobar`.
    std::unique_ptr<RE2> bounded;
    if (regex != nullptr) {
        const auto bound = [&](const char* end) {
            bounded = std::make_unique<RE2>("(?:^|\\W)(" + regex->pattern() + end +
                                                ")(?:\\W|$)",
                                            regex->options());
            return bounded->ok();
        };
        // A `\Q` that nothing ends takes the closing parenthesis for text.
        if (!bound("")) bound("\\E");
        if (!bounded->ok()) {
            throw std::invalid_argument("regex cannot be used with -w: " +
                                        bounded->error());
        }
    }
    nlohmann::json out = nlohmann::json::array();
    for (auto& r : results) {
        std::string path = r.value("path", "");
        int line_no = r.value("line", 0);
        int column = r.value("column", kColumnUnknown);
        if (path.empty() || line_no <= 0) {
            // Missing position → can't classify; drop to mirror grep -w
            // strictness (Go's regex `\bfoo\b` would simply not match).
            continue;
        }
        std::string text = read_match_line(r, path, line_no);
        text.resize(without_line_ending(text).size());

        if (bounded) {
            const re2::StringPiece line(text);
            re2::StringPiece found[2];
            size_t from = 0;
            bool kept = false;
            while (!kept && from <= text.size() &&
                   bounded->Match(line, from, text.size(), RE2::UNANCHORED,
                                  found, 2)) {
                kept = !found[1].empty();
                from = static_cast<size_t>(found[0].data() - line.data()) + 1;
            }
            if (!kept) continue;
            const auto at =
                static_cast<size_t>(found[1].data() - line.data());
            r["column"] = static_cast<int>(at);
            r["match"] = text.substr(at, found[1].size());
            out.push_back(std::move(r));
            continue;
        }

        const std::string match_str = r.value("match", std::string{});
        if (column == kColumnUnknown || match_str.empty() ||
            !match_at_word_boundary(
                text, static_cast<size_t>(column),
                static_cast<size_t>(column) + match_str.size())) {
            const std::string line =
                case_insensitive ? ascii_lower(text) : text;
            size_t best = std::string::npos;
            size_t best_size = 0;
            for (const auto& pattern : patterns) {
                if (pattern.empty()) continue;
                const std::string word =
                    case_insensitive ? ascii_lower(pattern) : pattern;
                size_t pos = line.find(word);
                while (pos != std::string::npos &&
                       !match_at_word_boundary(text, pos, pos + word.size())) {
                    pos = line.find(word, pos + 1);
                }
                if (pos < best) {
                    best = pos;
                    best_size = word.size();
                }
            }
            if (best == std::string::npos) continue;
            r["column"] = static_cast<int>(best);
            r["match"] = text.substr(best, best_size);
        }
        out.push_back(std::move(r));
    }
    return out;
}

/// Filters `results` to keep only rows whose `path` matches `include_re`
/// (when non-empty) and does NOT match `exclude_re` (when non-empty).
/// Mirrors Go's `displayStandardResults` which calls regexp.MatchString on
/// each result path. Pre-compiled regexes — no per-row compile.
///
/// Invalid regex syntax throws. Go's `regexp.Compile` path logged and
/// returned every row unfiltered with exit 0 — a deliberate divergence: a
/// caller that asked for a subset cannot tell it got the whole corpus.
std::string path_filter_error(const std::string& exclude_pattern,
                              const std::string& include_pattern) {
    RE2::Options opts(RE2::Quiet);
    opts.set_log_errors(false);
    const std::pair<const char*, const std::string*> filters[] = {
        {"--exclude", &exclude_pattern}, {"--include", &include_pattern}};
    for (const auto& [flag, pattern] : filters) {
        if (pattern->empty()) continue;
        RE2 re(*pattern, opts);
        if (!re.ok()) {
            return std::string("invalid ") + flag + " regex '" + *pattern +
                   "': " + re.error();
        }
    }
    return {};
}

nlohmann::json apply_path_filters(nlohmann::json results,
                                  const std::string& exclude_pattern,
                                  const std::string& include_pattern) {
    if (exclude_pattern.empty() && include_pattern.empty()) return results;

    if (std::string err = path_filter_error(exclude_pattern, include_pattern);
        !err.empty()) {
        throw std::invalid_argument(err);
    }

    // RE2 instances are compiled ONCE here per call and reused across every
    // result row in the loop below — no recompile per row.
    RE2::Options opts(RE2::Quiet);
    opts.set_log_errors(false);

    std::unique_ptr<RE2> exclude_re;
    std::unique_ptr<RE2> include_re;
    if (!exclude_pattern.empty()) {
        exclude_re = std::make_unique<RE2>(exclude_pattern, opts);
    }
    if (!include_pattern.empty()) {
        include_re = std::make_unique<RE2>(include_pattern, opts);
    }

    nlohmann::json out = nlohmann::json::array();
    for (auto& r : results) {
        std::string path = r.value("path", "");
        // Include: row must match. Empty path always fails an include filter.
        if (include_re) {
            if (path.empty() || !RE2::PartialMatch(path, *include_re)) continue;
        }
        // Exclude: row must NOT match. Empty path passes (nothing to exclude).
        if (exclude_re && !path.empty() &&
            RE2::PartialMatch(path, *exclude_re)) {
            continue;
        }
        out.push_back(std::move(r));
    }
    return out;
}

/// Strips the `object_id` field from each result row. Used when the user
/// passes `--no-ids` (default is include). Mirrors Go's
/// `searchtypes.PopulateDenseObjectIDs` toggle in cmd/lci/search.go:65 —
/// when `IncludeObjectIDs` is false, object_id stays unset (empty) and the
/// `omitempty` JSON tag drops it from the wire.
nlohmann::json strip_object_ids(nlohmann::json results) {
    for (auto& r : results) {
        if (r.contains("object_id")) r.erase("object_id");
    }
    return results;
}

/// Caps each file's match list at `max_count_per_file`. Pass-through when 0.
nlohmann::json apply_max_count_per_file(nlohmann::json results,
                                        int max_count_per_file) {
    if (max_count_per_file <= 0) return results;
    std::map<std::string, int> per_file;
    nlohmann::json out = nlohmann::json::array();
    for (auto& r : results) {
        std::string p = r.value("path", "");
        int& n = per_file[p];
        if (n >= max_count_per_file) continue;
        ++n;
        out.push_back(std::move(r));
    }
    return out;
}

/// Produces "filename: count" rows for --count. JSON shape uses {path,count}.
nlohmann::json count_per_file_rows(const nlohmann::json& results) {
    // Use the order that paths first appear so output is deterministic and
    // mirrors regular grep's "first hit decides position" behavior.
    std::vector<std::string> ordered;
    std::map<std::string, int> counts;
    for (const auto& r : results) {
        std::string p = r.value("path", "");
        if (p.empty()) continue;
        if (!counts.contains(p)) ordered.push_back(p);
        counts[p] += 1;
    }
    nlohmann::json out = nlohmann::json::array();
    for (const auto& p : ordered) {
        nlohmann::json row;
        row["path"] = p;
        row["count"] = counts[p];
        out.push_back(std::move(row));
    }
    return out;
}

/// Produces unique file paths (in first-seen order) for --files-with-matches.
/// JSON shape uses [{path}, ...] for forward compatibility.
nlohmann::json files_with_matches_rows(const nlohmann::json& results) {
    std::vector<std::string> ordered;
    std::set<std::string> seen;
    for (const auto& r : results) {
        std::string p = r.value("path", "");
        if (p.empty() || seen.contains(p)) continue;
        seen.insert(p);
        ordered.push_back(p);
    }
    nlohmann::json out = nlohmann::json::array();
    for (const auto& p : ordered) {
        nlohmann::json row;
        row["path"] = p;
        out.push_back(std::move(row));
    }
    return out;
}

/// Reads the line text for `(path, line_no)` from the result's embedded
/// `context` block when possible (avoids a disk read), falling back to the
/// file system. The server returns a 1-line window by default, so the context
/// block usually contains the matching line.
std::string read_match_line(const nlohmann::json& result,
                            const std::string& path, int line_no) {
    auto context = result.value("context", nlohmann::json::object());
    int start_line = context.value("start_line", 0);
    auto lines = context.value("lines", nlohmann::json::array());
    if (start_line > 0 && line_no >= start_line) {
        size_t idx = static_cast<size_t>(line_no - start_line);
        if (idx < lines.size()) {
            std::string text = lines[idx].get<std::string>();
            if (!text.empty() && text.back() == '\n') text.pop_back();
            return text;
        }
    }
    std::string text = read_line_from_file(path, line_no);
    if (!text.empty() && text.back() == '\n') text.pop_back();
    return text;
}

/// Reads `[from_line, to_line]` (1-based, inclusive) from `path`, returning
/// the lines as a vector. Trailing '\n' on each line is stripped to match the
/// formatting expected by JSON consumers and the text formatter.
std::vector<std::string> read_lines_range(const std::string& path,
                                          int from_line, int to_line) {
    std::vector<std::string> out;
    if (from_line <= 0 || to_line < from_line || path.empty()) return out;

    std::ifstream in(path);
    if (!in) return out;

    std::string line;
    int current = 0;
    while (std::getline(in, line)) {
        ++current;
        if (current < from_line) continue;
        if (current > to_line) break;
        if (!line.empty() && line.back() == '\n') line.pop_back();
        out.push_back(std::move(line));
    }
    return out;
}

/// Drops result rows whose `path` looks like a test file. Uses lci's existing
/// `is_test_file()` classifier (basename heuristics: `_test.`, `.test.`,
/// `.spec.`, `test_*`) and additionally drops any path that has a `tests/` or
/// `test/` directory component, so files like `tests/foo.cpp` are filtered
/// out even though their basename doesn't carry a test marker. This matches
/// the task spec: "skip files matching test file patterns (*_test.cpp,
/// test_*.cpp, *Test.cpp, *Tests.cpp, tests/ dir)".
bool path_is_test(std::string_view path) {
    if (lci::is_test_file(path)) return true;

    // Look for `/tests/` or `/test/` directory components (POSIX or Windows
    // separators). Cheap substring scan — paths in results are absolute or
    // relative but always normalized to forward slashes by the server.
    auto contains_dir = [&](std::string_view needle) {
        size_t pos = 0;
        while ((pos = path.find(needle, pos)) != std::string_view::npos) {
            // Match only when surrounded by separators (or at start).
            bool ok_left = (pos == 0) || path[pos - 1] == '/' ||
                           path[pos - 1] == '\\';
            // The needle ends with '/'; nothing to check on the right.
            if (ok_left) return true;
            ++pos;
        }
        return false;
    };
    if (contains_dir("tests/")) return true;
    if (contains_dir("test/")) return true;

    // Catch capitalized basenames Go's tests rely on (FooTest.cpp, FooTests.cpp).
    // The default classifier handles `_test.`, `.test.`, `.spec.`, `test_`
    // but not the trailing `Test`/`Tests` suffix style. Check the basename.
    auto last_slash = path.find_last_of("/\\");
    std::string_view base = (last_slash == std::string_view::npos)
                                ? path
                                : path.substr(last_slash + 1);
    auto last_dot = base.find_last_of('.');
    std::string_view stem = (last_dot == std::string_view::npos)
                                ? base
                                : base.substr(0, last_dot);
    auto ends_with = [](std::string_view s, std::string_view suffix) {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (ends_with(stem, "Test") || ends_with(stem, "Tests")) return true;
    return false;
}

/// Filters out result rows whose path matches `path_is_test()`. Stable order.
nlohmann::json apply_exclude_tests(nlohmann::json results) {
    nlohmann::json out = nlohmann::json::array();
    for (auto& r : results) {
        std::string p = r.value("path", "");
        if (!p.empty() && path_is_test(p)) continue;
        out.push_back(std::move(r));
    }
    return out;
}

/// Filters out result rows whose match line is comment-only. Reads the match
/// line via `read_match_line()` (uses the embedded context block when
/// present, falls back to disk). Classification delegates to the single
/// shared predicate lci::line_is_comment_only with the language resolved
/// from the row's path, so `--exclude-comments` (CLI) and `flags=nc` (MCP)
/// agree line-for-line. Stable order.
nlohmann::json apply_exclude_comments(nlohmann::json results) {
    nlohmann::json out = nlohmann::json::array();
    for (auto& r : results) {
        std::string path = r.value("path", "");
        int line_no = r.value("line", 0);
        if (path.empty() || line_no <= 0) {
            out.push_back(std::move(r));
            continue;
        }
        std::string text = read_match_line(r, path, line_no);
        const LangId lang = language_info_for_path(path).language;
        if (lci::line_is_comment_only(text, lang)) continue;
        out.push_back(std::move(r));
    }
    return out;
}

/// Replaces each result's `context` block with one that spans `[line - N,
/// line + N]` read fresh from disk. Used when `--context N` widens the window
/// beyond what the server returned (server defaults to 1 surrounding line).
/// Skipped entirely for invert-match rows — those carry their own pre-built
/// context block over a single synthesized line and rebuilding from disk
/// would be wrong (the row is, by definition, a non-match line).
nlohmann::json widen_context_blocks(nlohmann::json results, int context_lines) {
    if (context_lines <= 0) return results;
    for (auto& r : results) {
        std::string path = r.value("path", "");
        int line_no = r.value("line", 0);
        if (path.empty() || line_no <= 0) continue;

        int from = std::max(1, line_no - context_lines);
        int to = line_no + context_lines;
        auto lines = read_lines_range(path, from, to);
        if (lines.empty()) continue;

        nlohmann::json ctx;
        ctx["block_type"] = "lines";
        ctx["start_line"] = from;
        ctx["end_line"] = from + static_cast<int>(lines.size()) - 1;
        ctx["is_complete"] = true;
        nlohmann::json arr = nlohmann::json::array();
        for (auto& l : lines) arr.push_back(std::move(l));
        ctx["lines"] = std::move(arr);
        nlohmann::json matched = nlohmann::json::array();
        matched.push_back(line_no);
        ctx["matched_lines"] = matched;
        ctx["match_count"] = 1;
        r["context"] = std::move(ctx);
    }
    return results;
}

std::vector<std::string> resolve_scope_paths(
    const std::vector<std::string>& paths, const std::string& root,
    const std::string& cwd) {
    std::vector<std::string> out;
    out.reserve(paths.size());
    const std::string& effective_root = root.empty() ? cwd : root;
    std::filesystem::path root_norm =
        std::filesystem::path(effective_root).lexically_normal();
    std::filesystem::path cwd_path(cwd);
    for (const auto& token : paths) {
        std::filesystem::path p(token);
        std::filesystem::path abs =
            (p.is_absolute() ? p : (cwd_path / p)).lexically_normal();
        std::filesystem::path rel = abs.lexically_relative(root_norm);
        if (!rel.empty() && rel != std::filesystem::path(".") &&
            *rel.begin() != "..") {
            out.push_back(rel.generic_string());
        } else {
            out.push_back(token);
        }
    }
    return out;
}


// Extract the longest literal substring from an ECMAScript regex pattern.
// Used as a trigram seed so the engine narrows files before the local
// regex filter runs. Walks the pattern, skipping escape sequences and
// metacharacters, and tracks the longest contiguous literal run.
/// Every literal run of >=3 chars in `re`, deduplicated, appearance order —
/// the seed set for the regex fast path. The former single longest-run seed
/// was alternation-blind: `(?:panic|unreachable|todo|unimplemented)!` seeded
/// only "unimplemented", silently dropping every other branch's rows
/// (measured 1 of 1203 real sites). Rows containing ANY run are a superset
/// of rows containing the branch that matched; the RE2 row filter decides.
///
/// A run's final char is dropped before a `*`/`?`/`{` quantifier — `abc*`
/// can match "ab", so "abc" would over-narrow; `+` requires its char and
/// keeps it. Runs inside a wholly-optional group can still over-narrow
/// (pre-existing bound, unchanged).
namespace {

// A byte the index cannot fold the way RE2's case-insensitive matcher does.
// RE2 folds Unicode-aware (probed: k ~ U+212A KELVIN SIGN, s ~ U+017F LONG
// S, e-acute ~ E-acute) while the index's case-insensitive search folds
// ASCII only, so a -i seed holding one of these bytes certifies a present
// match absent. Both seed walkers break their literal run on it.
bool breaks_case_folded_seed(unsigned char c) {
    return c >= 0x80 || c == 'k' || c == 'K' || c == 's' || c == 'S';
}

// `re[i]` is the '?' after a '('. When the group is a flag group --
// "(?flags)" or "(?flags:" with flags from RE2's [imsU-] -- returns the
// index of its ':' or ')' and reports whether the flags touch case folding.
// Returns npos for every other "(?" form (named groups, lookarounds).
size_t flag_group_end(std::string_view re, size_t i, bool* folds_case) {
    *folds_case = false;
    for (size_t j = i + 1; j < re.size(); ++j) {
        char f = re[j];
        if (f == ':' || f == ')') return j;
        if (f == 'i') *folds_case = true;
        if (f != 'i' && f != 'm' && f != 's' && f != 'U' && f != '-')
            return std::string_view::npos;
    }
    return std::string_view::npos;
}

}  // namespace

std::vector<std::string> regex_literal_seeds(const std::string& re,
                                             bool case_insensitive) {
    std::vector<std::string> seeds;
    std::string cur;
    auto take = [&]() {
        if (cur.size() >= 3 &&
            std::find(seeds.begin(), seeds.end(), cur) == seeds.end()) {
            seeds.push_back(cur);
        }
        cur.clear();
    };
    for (size_t i = 0; i < re.size(); ++i) {
        char c = re[i];
        if (c == '\\' && i + 1 < re.size()) {
            // Escaped char is a literal; consume both.
            char esc = re[i + 1];
            // Skip char-class shorthands (\d, \w, \s, \b, etc.) — those
            // are not literals.
            if (std::isalpha(static_cast<unsigned char>(esc))) {
                take();
            } else if (esc >= '0' && esc <= '9') {
                // Octal escape (\101 is 'A'): its digits are not the text.
                take();
                size_t k = i + 2;
                while (k < re.size() && k < i + 4 && re[k] >= '0' &&
                       re[k] <= '7')
                    ++k;
                i = k - 1;
                continue;
            } else if (case_insensitive &&
                       breaks_case_folded_seed(
                           static_cast<unsigned char>(esc))) {
                take();
            } else {
                cur.push_back(esc);
            }
            ++i;
            continue;
        }
        switch (c) {
            case '*': case '?': case '{':
                // Quantifier can make the preceding char absent from a
                // match — drop it from the run before banking.
                if (!cur.empty()) cur.pop_back();
                take();
                if (c == '{') {
                    while (i + 1 < re.size() && re[i + 1] != '}') ++i;
                }
                break;
            case '(':
                take();
                // Group modifiers are syntax, not literals: skip the
                // "?:" of a non-capturing group (the ':' previously
                // leaked into the first branch's run — ":panic") and the
                // flags of "(?s:" / "(?i)" ("s:foobar" was banked for
                // `(?s:foobar)`, a seed no match carries).
                if (i + 1 < re.size() && re[i + 1] == '?') {
                    bool folds_case = false;
                    size_t end = flag_group_end(re, i + 1, &folds_case);
                    if (end != std::string_view::npos) i = end;
                }
                break;
            case '.': case '+':
            case '[': case ']': case ')':
            case '}': case '|':
            case '^': case '$':
                take();
                // Skip whole char class for [...].
                if (c == '[') {
                    while (i + 1 < re.size() && re[i + 1] != ']') ++i;
                }
                break;
            default:
                if (case_insensitive &&
                    breaks_case_folded_seed(static_cast<unsigned char>(c))) {
                    take();
                } else {
                    cur.push_back(c);
                }
                break;
        }
    }
    take();
    return seeds;
}

// Conservative answer to: does EVERY match of `re` necessarily contain a
// literal run of >=3 chars that regex_literal_seeds will bank? The seeded
// fast path is only sound when this holds — otherwise an alternation branch
// like the "ab" in `foobar|ab` matches text no seed row ever carries and is
// silently absent from -E results. Conservative = false on uncertainty,
// which costs a full scan, never a dropped result. Run/quantifier rules
// mirror regex_literal_seeds exactly (`*`/`?`/`{` drop the preceding char,
// `+` keeps it, `\d`-style shorthands and char classes break a run).
namespace {
struct SeedCoverage {
    std::string_view s;
    size_t i = 0;
    bool case_insensitive = false;
    // Set on an escape whose ARGUMENT bytes are not literal text (`\x41`,
    // `\x{41}`, `\pL`, `\p{Greek}`, `\Q...\E`): regex_literal_seeds banks
    // those bytes as a run ("41bc" for `\x41bc`), a seed no match carries.
    // Unsure means false — full scan, never a silently dropped match.
    bool unsure = false;

    char peek() const { return i < s.size() ? s[i] : '\0'; }

    // After a literal char or a group: consume a trailing quantifier.
    // For a literal char, `run` is the current guaranteed run length and is
    // updated in place. Returns false iff the quantifier voids a preceding
    // GROUP's guarantee (`*`, `?`, `{0,..}`).
    bool apply_quantifier(size_t* run) {
        char c = peek();
        if (c != '*' && c != '+' && c != '?' && c != '{') return true;
        ++i;
        if (c == '{') {
            size_t min = 0;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
                min = min * 10 + static_cast<size_t>(s[i] - '0');
                ++i;
            }
            while (i < s.size() && s[i] != '}') ++i;
            if (i < s.size()) ++i;  // consume '}'
            if (min == 0) {
                if (run && *run > 0) --*run;
                return false;
            }
            // min >= 1: the atom is required. Mirror the extractor, which
            // pops one char on `{` unconditionally — conservative.
            if (run && *run > 0) --*run;
            return true;
        }
        if (c == '+' ) return true;  // atom required at least once
        // '*' or '?': atom may be absent.
        if (run && *run > 0) --*run;
        return false;
    }

    // Parses a group body. Returns true if every match of the group carries
    // a seed. Consumes through the closing ')' (or end on imbalance — the
    // RE2 compile step reports the pattern error separately).
    bool parse_group() {
        // Non-capturing/flag groups: skip "?...:" prefix. Lookahead and
        // other `(?...)` forms make no guarantee about the consumed text;
        // parse to stay aligned but discard the result.
        bool usable = true;
        if (peek() == '?') {
            // A case-folding flag makes the group (or, for "(?i)", the rest
            // of the enclosing group) match text the case-sensitive seed
            // search cannot see.
            bool folds_case = false;
            if (flag_group_end(s, i, &folds_case) != std::string_view::npos &&
                folds_case) {
                unsure = true;
            }
            size_t j = i;
            while (j < s.size() && s[j] != ':' && s[j] != ')') ++j;
            if (j < s.size() && s[j] == ':') {
                i = j + 1;
            } else {
                usable = false;
                ++i;  // step past '?' so the body parse terminates
            }
        }
        bool g = parse_alt();
        if (peek() == ')') ++i;
        return usable && g;
    }

    // Alternation: every branch must guarantee a seed (a match takes ONE
    // branch, so the guarantee is only as strong as the weakest branch).
    bool parse_alt() {
        bool all = parse_concat();
        while (peek() == '|') {
            ++i;
            all = parse_concat() && all;
        }
        return all;
    }

    // Concatenation: ANY term guaranteeing a seed covers the whole concat
    // (the match contains every term's match).
    bool parse_concat() {
        size_t run = 0;  // current guaranteed literal run length
        bool guaranteed = false;
        while (i < s.size() && peek() != '|' && peek() != ')') {
            char c = s[i];
            if (c == '\\' && i + 1 < s.size()) {
                char esc = s[i + 1];
                i += 2;
                if (esc == 'x' || esc == 'p' || esc == 'P' || esc == 'Q' ||
                    esc == 'E' || (esc >= '0' && esc <= '9')) {
                    // \101 is octal: its digits are not the matched text.
                    unsure = true;
                    run = 0;
                } else if (std::isalpha(static_cast<unsigned char>(esc))) {
                    run = 0;  // \d \w \s \b ...: not a literal
                } else if (case_insensitive &&
                           breaks_case_folded_seed(
                               static_cast<unsigned char>(esc))) {
                    run = 0;
                } else {
                    ++run;
                    apply_quantifier(&run);
                }
            } else if (c == '(') {
                ++i;
                run = 0;  // group boundary breaks literal adjacency
                bool g = parse_group();
                if (!apply_quantifier(nullptr)) g = false;
                guaranteed = guaranteed || g;
            } else if (c == '[') {
                ++i;
                if (peek() == '^') ++i;
                if (peek() == ']') ++i;  // literal ']' first in class
                while (i < s.size() && s[i] != ']') ++i;
                if (i < s.size()) ++i;
                run = 0;
                apply_quantifier(nullptr);
            } else if (c == '.' || c == '^' || c == '$' || c == '}') {
                ++i;
                run = 0;
            } else if (c == '*' || c == '?' || c == '+' || c == '{') {
                // Quantifier applying to a preceding NON-literal atom
                // (class, dot, \d-style shorthand) — quantifiers after
                // literal chars/groups were already consumed by
                // apply_quantifier. Consume so it is not miscounted as a
                // literal char; the run is already broken.
                ++i;
                if (c == '{') {
                    while (i < s.size() && s[i] != '}') ++i;
                    if (i < s.size()) ++i;
                }
                run = 0;
            } else if (case_insensitive &&
                       breaks_case_folded_seed(
                           static_cast<unsigned char>(c))) {
                ++i;
                run = 0;  // the extractor breaks its run here too
            } else {
                ++i;
                ++run;
                apply_quantifier(&run);
            }
            if (run >= 3) guaranteed = true;
        }
        return guaranteed;
    }
};
}  // namespace

bool regex_every_match_has_seed(std::string_view pattern,
                                bool case_insensitive) {
    SeedCoverage p{pattern, 0, case_insensitive};
    const bool covered = p.parse_alt();
    return covered && !p.unsure;
}


std::string_view without_line_ending(std::string_view line) {
    if (!line.empty() && line.back() == '\n') line.remove_suffix(1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    return line;
}

// Filter result rows by re-matching their content line against the
// user-supplied regex. Drops rows whose context block has no line
// matching the regex; rows that do match get their `line`, `column`,
// and `match` updated to point at the first matching line in the block.
nlohmann::json regex_filter_results(nlohmann::json results,
                                    const RE2& re) {
    // RE2::Match() reports the matched StringPiece into a submatch array;
    // submatch[0] is the whole-match piece. We compute column by subtracting
    // its data() pointer from the line's start — zero copy, no smatch.position()
    // round-trip.
    nlohmann::json out = nlohmann::json::array();
    re2::StringPiece submatches[1];
    // Rows are remapped to whichever context-window line the regex matches,
    // so two seed rows on neighboring lines can land on the SAME output
    // line. Dedup by (path, remapped line): without it `grep -E` printed
    // identical rows back-to-back whenever a context window overlapped the
    // next seed hit.
    std::set<std::pair<std::string, int>> seen;
    for (auto& row : results) {
        // Server boundary: rows entering the CLI filter pipeline must
        // already honor the one column contract (lci/cli/column.h) —
        // 0-based byte offset, or kColumnUnknown when not recorded.
        assert(column_honors_contract(row.value("column", kColumnUnknown)) &&
               "server row column violates the 0-based column contract");
        auto& ctx = row["context"];
        if (!ctx.is_object() || !ctx.contains("lines") ||
            !ctx["lines"].is_array()) {
            continue;
        }
        int start_line = ctx.value("start_line", 1);
        const int own_line = row.value("line", start_line);
        const int window = static_cast<int>(ctx["lines"].size());

        auto match_at = [&](int idx) -> bool {
            if (idx < 0 || idx >= window) return false;
            const auto& line_json = ctx["lines"][static_cast<size_t>(idx)];
            const std::string stored = line_json.is_string()
                                           ? line_json.get<std::string>()
                                           : "";
            const std::string_view line = without_line_ending(stored);
            re2::StringPiece input(line.data(), line.size());
            if (!re.Match(input, 0, line.size(), RE2::UNANCHORED,
                          submatches, 1)) {
                return false;
            }
            auto position = submatches[0].data() - line.data();
            row["line"] = start_line + idx;
            // Column contract (lci/cli/column.h): 0-based byte offset, the
            // same base the server's literal-match engine emits.
            row["column"] = static_cast<int>(position);
            row["match"] = std::string(submatches[0].data(),
                                       submatches[0].size());
            return true;
        };

        // The row's OWN matched line takes priority; only when it doesn't
        // match does the rest of the window get a chance (context recovery
        // for regexes whose hit line carried no literal seed).
        bool kept = match_at(own_line - start_line);
        for (int idx = 0; !kept && idx < window; ++idx) {
            if (idx == own_line - start_line) continue;
            kept = match_at(idx);
        }
        if (!kept) continue;
        auto key = std::make_pair(row.value("path", std::string{}),
                                  row.value("line", 0));
        if (seen.contains(key)) continue;
        seen.insert(key);
        out.push_back(std::move(row));
    }
    return out;
}

std::vector<std::string> split_literal_alternation(std::string_view pattern) {
    std::vector<std::string> branches;
    if (pattern.find('|') == std::string_view::npos) return branches;
    // Any regex metacharacter (other than the splitting '|') disqualifies the
    // whole pattern: it is a real regex and belongs to --regex.
    constexpr std::string_view kMeta = "\\.*+?()[]{}^$";
    if (pattern.find_first_of(kMeta) != std::string_view::npos) {
        return branches;
    }
    size_t start = 0;
    while (true) {
        size_t bar = pattern.find('|', start);
        std::string_view branch =
            bar == std::string_view::npos
                ? pattern.substr(start)
                : pattern.substr(start, bar - start);
        if (branch.empty()) return {};  // "a||b", "|a", "a|" — not literal OR.
        branches.emplace_back(branch);
        if (bar == std::string_view::npos) break;
        start = bar + 1;
    }
    if (branches.size() < 2) return {};
    return branches;
}

nlohmann::json group_rows_by_file(const nlohmann::json& results,
                                  const std::vector<std::string>& terms,
                                  bool case_insensitive) {
    auto fold = [case_insensitive](std::string s) {
        if (case_insensitive) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
        }
        return s;
    };
    // Folded term -> original query-term spelling (the reported key).
    std::vector<std::pair<std::string, const std::string*>> folded_terms;
    folded_terms.reserve(terms.size());
    for (const auto& t : terms) folded_terms.emplace_back(fold(t), &t);

    struct Group {
        std::string path;
        int count = 0;
        std::vector<int> lines;
        nlohmann::json term_counts = nlohmann::json::object();
    };
    std::vector<Group> groups;
    std::map<std::string, size_t> group_of;  // path -> index (bounded rows).

    for (const auto& row : results) {
        if (!row.is_object()) continue;
        std::string path = row.value("path", std::string{});
        auto [it, inserted] = group_of.emplace(path, groups.size());
        if (inserted) {
            groups.push_back({});
            groups.back().path = std::move(path);
        }
        Group& g = groups[it->second];
        ++g.count;
        g.lines.push_back(row.value("line", 0));
        std::string match = fold(row.value("match", std::string{}));
        for (const auto& [folded, original] : folded_terms) {
            if (match == folded) {
                auto& slot = g.term_counts[*original];
                slot = (slot.is_number_integer() ? slot.get<int>() : 0) + 1;
                break;
            }
        }
    }

    nlohmann::json out = nlohmann::json::array();
    for (auto& g : groups) {
        std::sort(g.lines.begin(), g.lines.end());
        g.lines.erase(std::unique(g.lines.begin(), g.lines.end()),
                      g.lines.end());
        out.push_back({{"path", std::move(g.path)},
                       {"count", g.count},
                       {"lines", g.lines},
                       {"terms", std::move(g.term_counts)}});
    }
    return out;
}

}  // namespace grep_filters
}  // namespace cli
}  // namespace lci
