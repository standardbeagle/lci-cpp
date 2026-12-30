// Internal helpers for `lci symbols` filter and sort flags. Exposed via this
// header so unit tests in tests/cli_test.cpp can exercise the pure logic
// without going through the full CLI/server pipeline. Not part of the public
// API.
//
// Helpers exposed:
//
//   - `is_glob_pattern(s)` — Returns true if `s` contains glob metacharacters
//     (`*`, `?`, `[`). Mirrors the heuristic used by gitignore.cpp:68 to
//     distinguish a substring filter from a glob.
//
//   - `sort_symbols(symbols, sort_key)` — Stable sort over the input array
//     by the named key. Supported keys: `name` (default), `complexity`
//     (descending), `refs` (incoming + outgoing, descending), `line`
//     (ascending, secondary by file path), `params` (descending). Unknown
//     keys are treated as `name`. Pass-through when `sort_key` is empty.
//
//   - `apply_max_limit(symbols, max_results)` — Truncates the array to at
//     most `max_results` entries. Pass-through when `max_results <= 0`.

#pragma once

#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace lci {
namespace cli {
namespace symbol_filters {

/// Returns true if `s` contains any glob metacharacter (`*`, `?`, `[`).
/// A bare substring (no metacharacters) returns false and is intended to be
/// passed to the server as `file`; a glob goes there as `file_glob`.
bool is_glob_pattern(std::string_view s);

/// Stable sort over the symbols array by the named key. Supported keys:
///   - `name`        — ascending by name (default for empty/unknown keys)
///   - `complexity`  — descending by complexity
///   - `refs`        — descending by incoming_refs + outgoing_refs
///   - `line`        — ascending by file then line
///   - `params`      — descending by parameter_count
/// Pass-through when `sort_key` is empty.
nlohmann::json sort_symbols(nlohmann::json symbols, std::string_view sort_key);

/// Truncates the symbols array to at most `max_results` entries.
/// Pass-through when `max_results <= 0`.
nlohmann::json apply_max_limit(nlohmann::json symbols, int max_results);

}  // namespace symbol_filters
}  // namespace cli
}  // namespace lci
