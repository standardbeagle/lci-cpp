#include <lci/cli/commands.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <nlohmann/json.hpp>
#include <lci/server/server.h>

// S9: every `lci debug` number comes from the running index server's own
// /status and /stats endpoints. The previous implementation ran a second,
// private extractor (the old src/symbol-linker tree, since deleted) and printed hardcoded
// zeros as measurements ("Total Symbols: 0", "0 files processed") — fabricated
// data, banned by karpathy-principles rule 6. A subcommand that cannot reach
// a server exits non-zero with "server not running" rather than printing
// invented numbers.

namespace lci {
namespace cli {

namespace {

struct ServerSnapshot {
    std::string address;
    IndexStatus status;
    StatsResponse stats;
    bool stats_available = false;
};

// Connects to an already-running server WITHOUT spawning one (debug/status
// are queries, not supervisors). Prints "server not running" and returns
// false when no server answers.
bool query_server(const std::string& root, ServerSnapshot& out) {
    std::string neighbour;
    const auto server = find_server_for_root(root, out.address, neighbour);
    if (!server) {
        std::printf("server not running\n");
        if (!neighbour.empty()) {
            std::fprintf(stderr, "The server on this root's address serves %s\n",
                         neighbour.c_str());
        }
        return false;
    }
    Client& client = *server;
    std::string err;
    auto status = client.get_status(err);
    if (!status) {
        std::fprintf(stderr, "Error: failed to get server status: %s\n",
                     err.c_str());
        return false;
    }
    out.status = *status;
    // /stats refuses until the index is ready; absence is reported, never
    // faked with zeros.
    err.clear();
    if (auto stats = client.get_stats(err)) {
        out.stats = *stats;
        out.stats_available = true;
    }
    return true;
}

std::filesystem::path display_root(const Config& cfg) {
    if (!cfg.project.root.empty()) return cfg.project.root;
    std::error_code ec;
    auto cwd = std::filesystem::current_path(ec);
    return ec ? std::filesystem::path(".") : cwd;
}

}  // namespace

// -- debug info ---------------------------------------------------------------

int run_debug_info(const GlobalFlags& flags, bool verbose, bool incremental) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }
    if (incremental) {
        // Report on stdout: this is the command's answer, not a crash, and the
        // CLI golden for this invocation captures stdout only.
        std::printf(
            "debug info: --incremental is not supported — debug info reports "
            "the running server's /status numbers only\n");
        return 1;
    }

    ServerSnapshot snap;
    if (!query_server(display_root(cfg).string(), snap)) {
        return 1;
    }

    std::printf("Debug Info - Lightning Code Index\n");
    std::printf("Root Path: %s\n", display_root(cfg).string().c_str());
    std::printf("Server: %s\n", snap.address.c_str());
    std::printf("\n");
    if (snap.status.ready) {
        std::printf("Status: ready\n");
    } else if (snap.status.indexing_active) {
        std::printf("Status: indexing (%d%% complete, phase %s)\n",
                    snap.status.percent_complete, snap.status.phase.c_str());
    } else {
        std::printf("Status: not ready\n");
    }
    std::printf("Files indexed: %d\n", snap.status.file_count);
    std::printf("Symbols indexed: %d\n", snap.status.symbol_count);
    if (snap.stats_available) {
        std::printf("Index size: %lld bytes\n",
                    static_cast<long long>(snap.stats.index_size_bytes));
        std::printf("Build duration: %lld ms\n",
                    static_cast<long long>(snap.stats.build_duration_ms));
        std::printf("Uptime: %.3f s\n", snap.stats.uptime_seconds);
        if (snap.stats.num_threads >= 0) {
            std::printf("Threads: %d\n", snap.stats.num_threads);
        } else {
            std::printf("Threads: unavailable\n");
        }
        std::printf("RSS: %.1f MB\n", snap.stats.memory_rss_mb);
    } else {
        std::printf("Stats: unavailable (index not ready)\n");
    }
    if (verbose) {
        // Verbose: dump the raw /status payload the numbers came from.
        std::printf("\nRaw /status:\n");
        nlohmann::json j;
        j["ready"] = snap.status.ready;
        j["file_count"] = snap.status.file_count;
        j["symbol_count"] = snap.status.symbol_count;
        j["indexing_active"] = snap.status.indexing_active;
        j["files_scanned"] = snap.status.files_scanned;
        j["percent_complete"] = snap.status.percent_complete;
        j["phase"] = snap.status.phase;
        std::printf("%s\n", j.dump(2).c_str());
    }
    return 0;
}

// -- debug validate -----------------------------------------------------------
//
// The server's /validate check (lci/indexing/index_consistency.h), each check
// with how many items it examined. The exit code is 0 only when every check
// ran and found nothing.

int run_debug_validate(const GlobalFlags& flags, bool incremental) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }
    if (incremental) {
        std::printf(
            "debug validate: --incremental is not supported — the running "
            "server checks its whole index\n");
        return 1;
    }

    const std::string root = display_root(cfg).string();
    std::string address;
    std::string neighbour;
    const auto server = find_server_for_root(root, address, neighbour);
    if (!server) {
        std::printf("server not running\n");
        if (!neighbour.empty()) {
            std::fprintf(stderr, "The server on this root's address serves %s\n",
                         neighbour.c_str());
        }
        return 1;
    }
    std::string err;
    const auto report = server->validate(err);
    if (!report) {
        std::fprintf(stderr, "Error: failed to check the index: %s\n",
                     err.c_str());
        return 1;
    }

    std::printf("Index consistency check: %s\n", root.c_str());
    int64_t examined = 0;
    for (const auto& check : report->at("checks")) {
        const auto checked = check.at("checked").get<int64_t>();
        examined += checked;
        std::printf("  %-24s checked %8lld  violations %lld\n",
                    check.at("name").get<std::string>().c_str(),
                    static_cast<long long>(checked),
                    static_cast<long long>(
                        check.at("violations").get<int64_t>()));
    }
    const auto violations = report->at("violation_count").get<int64_t>();
    if (violations != 0) {
        std::printf("\n%lld violation(s):\n",
                    static_cast<long long>(violations));
        for (const auto& line : report->at("violation_samples")) {
            std::printf("  %s\n", line.get<std::string>().c_str());
        }
        return 1;
    }
    std::printf("\nNo violations in %lld examined items\n",
                static_cast<long long>(examined));
    return 0;
}

// -- debug export -------------------------------------------------------------

int run_debug_export(const GlobalFlags& flags, const std::string& output,
                     bool verbose, bool incremental) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }
    if (incremental) {
        std::printf(
            "debug export: --incremental is not supported — export writes the "
            "running server's /status + /stats numbers only\n");
        return 1;
    }

    std::printf("Exporting Debug Information\n");
    std::printf("Root Path: %s\n", cfg.project.root.c_str());
    std::printf("Output File: %s\n", output.c_str());
    std::printf("\n");

    ServerSnapshot snap;
    if (!query_server(display_root(cfg).string(), snap)) {
        return 1;
    }
    if (!snap.stats_available) {
        std::fprintf(stderr,
                     "Error: server index not ready; /stats unavailable\n");
        return 1;
    }

    nlohmann::json data;
    data["root"] = display_root(cfg).string();
    data["ready"] = snap.status.ready;
    data["file_count"] = snap.stats.file_count;
    data["symbol_count"] = snap.stats.symbol_count;
    data["index_size_bytes"] = snap.stats.index_size_bytes;
    data["build_duration_ms"] = snap.stats.build_duration_ms;
    data["memory_rss_mb"] = snap.stats.memory_rss_mb;
    data["uptime_seconds"] = snap.stats.uptime_seconds;
    data["search_count"] = snap.stats.search_count;
    data["avg_search_time_ms"] = snap.stats.avg_search_time_ms;

    const std::string json_str = data.dump(2);

    std::ofstream ofs(output);
    if (!ofs) {
        std::cerr << "Error: failed to write debug info to file: " << output
                  << "\n";
        return 1;
    }
    ofs << json_str << "\n";
    ofs.close();

    std::printf("Debug information exported to %s\n", output.c_str());
    std::printf("File size: %zu bytes\n", json_str.size());

    if (verbose) {
        std::printf("\nPreview (first 500 characters):\n");
        std::printf("----------------------------------------\n");
        if (json_str.size() > 500) {
            std::printf("%s...\n", json_str.substr(0, 500).c_str());
        } else {
            std::printf("%s\n", json_str.c_str());
        }
    }

    return 0;
}

}  // namespace cli
}  // namespace lci
