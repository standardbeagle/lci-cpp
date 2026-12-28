#pragma once

// Internals shared between run_search (search.cpp) and run_grep (grep.cpp)
// after the per-command split. Not part of any public API.

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include <lci/cli/commands.h>

#include <nlohmann/json.hpp>

namespace lci {

class Client;

namespace cli {

/// Every row of every pattern.
inline constexpr int kAllRows = 0;

/// Searches for each literal pattern and merges the rows: one per (path, line),
/// the first occurrence wins, so the first pattern's ranking is kept. `limit`
/// bounds the rows asked for per pattern. A caller that filters, counts or
/// groups the rows passes kAllRows: a limit before a filter reports what lies
/// past it as absent. The answer holds `"truncated": true` when the server's
/// own ceiling cut it.
std::optional<nlohmann::json> search_patterns(
    Client& client, const std::vector<std::string>& patterns, int limit,
    bool case_insensitive, std::string& error,
    const std::vector<std::string>& paths, const std::string& at = {});

/// `--json` output. A path or a source line need not be UTF-8; a bad byte is
/// replaced rather than ending the command.
inline std::string json_text(const nlohmann::json& value) {
    return value.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
}

/// Renders search/grep results (text or --json) and returns the exit code.
int render_search_output(const SearchCommandOptions& options,
                         nlohmann::json& response, double elapsed_ms,
                         std::chrono::steady_clock::time_point verbose_start);

}  // namespace cli
}  // namespace lci
