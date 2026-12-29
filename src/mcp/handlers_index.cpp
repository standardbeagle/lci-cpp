#include <lci/mcp/handlers_index.h>

#include <algorithm>
#include <tuple>
#include <chrono>
#include <string>
#include <vector>

#include <lci/core/file_content_store.h>
#include <lci/core/portable.h>
#include <lci/core/trigram.h>
#include <lci/mcp/time_format.h>
#include <lci/core/reference_tracker.h>
#include <lci/git/analyzer.h>
#include <lci/git/provider.h>
#include <lci/git/types.h>
#include <lci/indexing/master_index.h>
#include <lci/language_map.h>
#include <lci/search/search_engine.h>
#include <lci/symbol.h>

namespace lci {
namespace mcp {

// -- Helpers ------------------------------------------------------------------

namespace {

/// Converts a string to lowercase.
std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return s;
}

/// Clamps an integer to a range.
int clamp_int(int value, int lo, int hi) {
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

/// Classifies programming language from file extension via the central
/// ext->language table (lci::language_map). Unknown/extensionless paths
/// report "unknown" (to_string(LangId::Unknown)).
std::string language_from_path(const std::string& path) {
    return std::string(to_string(language_info_for_path(path).language));
}

/// Computes total bytes across all indexed file contents.
int64_t compute_total_size_bytes(MasterIndex& indexer) {
    int64_t total = 0;
    const auto& store = indexer.file_content_store();
    for (auto fid : indexer.get_all_file_ids()) {
        auto sv = store.get_content(fid);
        total += static_cast<int64_t>(sv.size());
    }
    return total;
}

/// Builds the symbol type distribution map.
nlohmann::json get_symbols_by_type(ReferenceTracker& tracker,
                                   MasterIndex& indexer) {
    nlohmann::json result = nlohmann::json::object();
    auto file_ids = indexer.get_all_file_ids();
    // Pin the snapshot for the whole scan: get_file_enhanced_symbols returns
    // const EnhancedSymbol* into the snapshot, dereferenced in the inner loop.
    auto rt_snap = tracker.pin();
    for (auto fid : file_ids) {
        auto symbols = rt_snap->get_file_enhanced_symbols(fid);
        for (const auto& sym : symbols) {
            if (!sym) continue;
            auto type_name = std::string(to_string(sym->symbol.type));
            if (result.contains(type_name)) {
                result[type_name] = result[type_name].get<int>() + 1;
            } else {
                result[type_name] = 1;
            }
        }
    }
    return result;
}

/// Builds the language distribution map.
nlohmann::json get_files_by_language(MasterIndex& indexer) {
    nlohmann::json result = nlohmann::json::object();
    auto file_ids = indexer.get_all_file_ids();
    for (auto fid : file_ids) {
        auto path = indexer.get_file_path(fid);
        if (path.empty()) continue;
        auto lang = language_from_path(path);
        if (result.contains(lang)) {
            result[lang] = result[lang].get<int>() + 1;
        } else {
            result[lang] = 1;
        }
    }
    return result;
}

const char* phase_name(MasterIndex::IndexingPhase phase) {
    switch (phase) {
        case MasterIndex::IndexingPhase::Scanning: return "scanning";
        case MasterIndex::IndexingPhase::Indexing: return "indexing";
        case MasterIndex::IndexingPhase::Merging:  return "merging";
        case MasterIndex::IndexingPhase::Idle:     return "idle";
    }
    return "idle";
}

/// The live run, from the source /status reports. The counts get_stats()
/// stores are the previous run's until this one commits.
nlohmann::json progress_json(const MasterIndex& indexer, bool indexing) {
    const auto live = indexer.get_progress();
    const bool scanning = live.phase == MasterIndex::IndexingPhase::Scanning;
    nlohmann::json j;
    j["is_indexing"] = indexing;
    j["phase"] = phase_name(live.phase);
    j["total_files"] = live.files_total;
    j["files_scanned"] = live.files_scanned;
    j["files_processed"] = scanning ? 0 : live.files_scanned;
    j["elapsed_ms"] = live.elapsed_ms;
    if (live.files_total > 0) {
        j["overall_progress"] = static_cast<double>(live.percent_complete);
    }
    return j;
}

/// Process memory and the index's bytes by component. A figure the platform
/// cannot report is left out.
nlohmann::json memory_json(const MasterIndex& indexer) {
    nlohmann::json j;
    const auto proc = portable::read_process_memory();
    if (proc.rss_bytes >= 0) j["rss_bytes"] = proc.rss_bytes;
    if (proc.rss_anon_bytes >= 0) j["rss_anon_bytes"] = proc.rss_anon_bytes;
    const auto m = indexer.memory_breakdown();
    auto& index = j["index"];
    index["postings_bytes"] = m.postings_bytes;
    index["references_bytes"] = m.references_bytes;
    index["symbols_bytes"] = m.symbols_bytes;
    index["trigram_bloom_bytes"] = m.trigram_bloom_bytes;
    index["content_store_bytes"] = m.content_store_bytes;
    index["total_bytes"] = m.total();
    return j;
}

}  // namespace

// -- handle_index_stats -------------------------------------------------------

ToolResult handle_index_stats(const nlohmann::json& params,
                              MasterIndex& indexer,
                              const std::optional<WatchStatus>& watch) {
    auto mode = to_lower(params.value("mode", "summary"));
    bool include_memory = params.value("include_memory", false);
    bool include_components = params.value("include_components", false);

    if (mode != "summary" && mode != "detailed" && mode != "progress" &&
        mode != "health") {
        return make_error_response(
            "index_stats",
            "unknown mode: " + mode +
                " (use summary, detailed, progress, or health)");
    }

    auto stats = indexer.get_stats();
    // Every component publishes in one commit, so they are ready together:
    // once a generation is published, and not while it is half written.
    const bool ready =
        indexer.snapshot_publish_count() > 0 && !indexer.incomplete();

    auto now = std::chrono::system_clock::now();

    nlohmann::json response;
    // Match Go shape: ISO8601 string (RFC3339Nano with local zone) under
    // `timestamp` key. Previously emitted `timestamp_ms` int — fixed in
    // iter-8 (DART-vJrTKPxyk7RF) to align with Go's time.Time JSON marshal.
    response["timestamp"] = format_rfc3339_nano_local(now);
    response["server_ready"] = ready;
    response["status"] = stats.is_indexing ? "indexing" : "ready";
    if (stats.is_indexing || mode == "progress") {
        response["progress"] = progress_json(indexer, stats.is_indexing);
    }
    if (watch) {
        response["watcher"] = {{"enabled", true},
                               {"pending_events", watch->pending_events}};
    }

    response["file_count"] = stats.total_files;
    response["symbol_count"] = stats.total_symbols;
    response["reference_count"] = stats.total_references;
    // Match Go shape: sum of all indexed file content sizes. Previously
    // omitted — fixed in iter-8 (DART-vJrTKPxyk7RF) using FileContentStore.
    response["total_size_bytes"] = compute_total_size_bytes(indexer);
    response["index_time_ms"] = stats.indexing_time_ns / 1000000;

    // Component health for detailed/health modes
    if (mode == "detailed" || mode == "health" || include_components) {
        auto& tracker = indexer.ref_tracker();
        auto ref_stats = tracker.get_reference_stats();
        nlohmann::json health;
        health["symbol_index_ready"] = ready;
        health["trigram_index_ready"] = ready;
        health["ref_tracker_ready"] = ready;
        health["call_graph_populated"] = tracker.has_relationships();
        health["file_content_store_ready"] = ready;
        health["trigram_filtered_files"] =
            indexer.trigram_index().bloom_file_count();
        health["content_store_files"] =
            indexer.file_content_store().get_file_count();
        health["reference_stats"]["total_symbols"] = ref_stats.total_symbols;
        health["reference_stats"]["total_references"] =
            ref_stats.total_references;
        response["component_health"] = std::move(health);

        // Collect warnings
        nlohmann::json warnings = nlohmann::json::array();
        if (!tracker.has_relationships()) {
            warnings.push_back(
                "Call graph is empty - relationship queries may return no data");
        }
        if (!warnings.empty()) {
            response["warnings"] = std::move(warnings);
        }
    }

    if (mode == "detailed" || include_memory) {
        response["memory_usage"] = memory_json(indexer);
    }

    return make_json_response(response);
}

// -- handle_debug_info --------------------------------------------------------

ToolResult handle_debug_info(const nlohmann::json& params,
                             MasterIndex& indexer) {
    auto mode = to_lower(params.value("mode", "overview"));
    int max_results = clamp_int(params.value("max_results", 20), 1, 100);

    auto now = std::chrono::system_clock::now();
    auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      now.time_since_epoch())
                      .count();

    auto& tracker = indexer.ref_tracker();
    const std::string& root = indexer.config().project.root;

    nlohmann::json response;
    response["mode"] = mode;
    response["timestamp_ms"] = now_ms;

    if (mode == "overview") {
        auto stats = indexer.get_stats();
        auto lang_breakdown = get_files_by_language(indexer);
        auto type_breakdown = get_symbols_by_type(tracker, indexer);

        double avg_symbols = 0.0;
        if (stats.total_files > 0) {
            avg_symbols = static_cast<double>(stats.total_symbols) /
                          static_cast<double>(stats.total_files);
        }
        double avg_refs = 0.0;
        if (stats.total_symbols > 0) {
            avg_refs = static_cast<double>(stats.total_references) /
                       static_cast<double>(stats.total_symbols);
        }

        nlohmann::json overview;
        overview["total_files"] = stats.total_files;
        overview["total_symbols"] = stats.total_symbols;
        overview["total_references"] = stats.total_references;
        overview["unique_languages"] = static_cast<int>(lang_breakdown.size());
        overview["avg_symbols_per_file"] = avg_symbols;
        overview["avg_refs_per_symbol"] = avg_refs;
        overview["language_breakdown"] = std::move(lang_breakdown);
        overview["type_breakdown"] = std::move(type_breakdown);
        response["overview"] = std::move(overview);
    } else if (mode == "symbols" || mode == "types") {
        response["symbols_by_type"] = get_symbols_by_type(tracker, indexer);
    } else if (mode == "references") {
        // Get top referenced symbols
        auto& sym_store = indexer.ref_tracker();
        // Pin the snapshot for the scan: get_file_enhanced_symbols returns
        // const EnhancedSymbol* into the snapshot, dereferenced in the loop.
        auto rt_snap = sym_store.pin();
        auto file_ids = indexer.get_all_file_ids();

        struct SymRef {
            std::string name;
            std::string type;
            std::string path;
            int incoming;
        };
        std::vector<SymRef> all_refs;

        for (auto fid : file_ids) {
            auto fp = indexer.get_file_path(fid);
            auto symbols = rt_snap->get_file_enhanced_symbols(fid);
            for (const auto& sym : symbols) {
                if (!sym) continue;
                int inc = static_cast<int>(sym->incoming_ref_count);
                if (inc > 0) {
                    all_refs.push_back({sym->symbol.name,
                                        std::string(to_string(sym->symbol.type)),
                                        fp, inc});
                }
            }
        }

        std::sort(all_refs.begin(), all_refs.end(),
                  [](const SymRef& a, const SymRef& b) {
                      // Full key: the max_results cut must not depend on
                      // get_all_file_ids() hash order among ties.
                      if (a.incoming != b.incoming)
                          return a.incoming > b.incoming;
                      return std::tie(a.path, a.name, a.type) <
                             std::tie(b.path, b.name, b.type);
                  });

        if (static_cast<int>(all_refs.size()) > max_results) {
            all_refs.resize(static_cast<size_t>(max_results));
        }

        nlohmann::json top = nlohmann::json::array();
        for (const auto& sr : all_refs) {
            nlohmann::json item;
            item["symbol_name"] = sr.name;
            item["symbol_type"] = sr.type;
            item["file_path"] = std::string(relative_to_root(sr.path, root));
            item["incoming_refs"] = sr.incoming;
            top.push_back(std::move(item));
        }
        response["top_referenced_symbols"] = std::move(top);
    } else if (mode == "files") {
        response["files_by_language"] = get_files_by_language(indexer);

        // Optional specific file info
        int file_id_param = params.value("file_id", 0);
        auto file_path_param = params.value("file_path", "");
        bool verbose = params.value("verbose", false);
        bool wants_file = file_id_param > 0 || !file_path_param.empty();

        FileID target_fid = 0;
        if (file_id_param > 0) {
            target_fid = static_cast<FileID>(file_id_param);
        } else if (!file_path_param.empty()) {
            // file_map keys on the absolute stored path. Accept both a
            // root-relative arg (resolved against the project root) and an
            // absolute one, so callers don't have to guess the stored form.
            target_fid = indexer.path_to_id(file_path_param);
            if (target_fid == 0 && !root.empty() &&
                file_path_param.front() != '/') {
                target_fid = indexer.path_to_id(root + "/" + file_path_param);
            }
        }

        auto fp = target_fid != 0 ? indexer.get_file_path(target_fid)
                                   : std::string();
        if (wants_file && fp.empty()) {
            // Fail loud (Karpathy #6): the caller named a specific file that
            // isn't indexed — a bare files_by_language map silently hides the
            // miss. Surface the offending target with a recovery hint.
            std::string target = file_id_param > 0
                ? ("file_id " + std::to_string(file_id_param))
                : ("file_path '" + file_path_param + "'");
            response["hint"] =
                "no indexed file for " + target +
                " (file paths are project-root-relative; drop the arg to list "
                "files_by_language, or use find_files to locate it)";
        } else if (target_fid != 0 && !fp.empty()) {
            {
                // Pin the snapshot: get_file_enhanced_symbols returns const
                // EnhancedSymbol* into it, dereferenced in the verbose loop.
                auto rt_snap = tracker.pin();
                auto symbols = rt_snap->get_file_enhanced_symbols(target_fid);
                nlohmann::json fi;
                fi["file_id"] = static_cast<int>(target_fid);
                fi["file_path"] = std::string(relative_to_root(fp, root));
                fi["language"] = language_from_path(fp);
                fi["symbol_count"] = static_cast<int>(symbols.size());

                if (verbose) {
                    nlohmann::json sym_list = nlohmann::json::array();
                    for (const auto& sym : symbols) {
                        if (!sym) continue;
                        nlohmann::json s;
                        s["name"] = sym->symbol.name;
                        s["type"] = std::string(to_string(sym->symbol.type));
                        s["line"] = sym->symbol.line;
                        s["is_exported"] = sym->is_exported;
                        s["incoming_refs"] =
                            static_cast<int>(sym->incoming_ref_count);
                        s["outgoing_refs"] =
                            static_cast<int>(sym->outgoing_ref_count);
                        sym_list.push_back(std::move(s));
                    }
                    fi["symbols"] = std::move(sym_list);
                }
                response["file_info"] = std::move(fi);
            }
        }
    } else {
        return make_error_response(
            "debug_info", "unknown mode: " + mode +
                              " (use overview, symbols, references, types, "
                              "or files)");
    }

    return make_json_response(response);
}

// -- handle_git_analysis ------------------------------------------------------

ToolResult handle_git_analysis(const nlohmann::json& params,
                               MasterIndex& indexer) {
    // Validate input before doing any work. Scope (default 'staged') matches
    // the CLI/HTTP surface; mirrors IndexServer::handle_git_analyze.
    git::AnalysisParams ga = git::AnalysisParams::defaults();
    auto scope = params.value("scope", std::string("staged"));
    if (auto parsed = git::parse_analysis_scope(scope)) {
        ga.scope = *parsed;
    } else {
        return make_error_response("git_analysis", "invalid scope: " + scope);
    }

    const std::string& root = indexer.config().project.root;
    git::Provider provider;
    if (!git::Provider::create(root, provider)) {
        // Absent precondition, not a tool error: an isError result reads as a
        // code failure to agent callers. Answer with an explicit
        // not-applicable payload instead — and never fake report data.
        nlohmann::json na;
        na["operation"] = "git_analysis";
        na["available"] = false;
        na["reason"] =
            "not a git repository: " + (root.empty() ? "<no root>" : root);
        na["hint"] = "git_analysis needs a git checkout at the project root";
        return make_json_response(na);
    }
    // create() resolves upward: an untracked project root nested in some
    // OUTER repo (gitignored corpora, playgrounds) would silently analyze
    // that repo and report a truthful-looking "no changes" about code the
    // root has no files in. A tracked subdir is a legitimate monorepo
    // checkout and stays analyzable.
    if (provider.repo_root() != root && !provider.tracks_any(root)) {
        nlohmann::json na;
        na["operation"] = "git_analysis";
        na["available"] = false;
        na["reason"] = "project root is untracked in the enclosing git "
                       "repository at " +
                       provider.repo_root();
        na["hint"] =
            "git_analysis would describe the enclosing repository, not this "
            "project; init a repository at the project root to analyze it";
        return make_json_response(na);
    }

    ga.base_ref = params.value("base_ref", std::string());
    ga.target_ref = params.value("target_ref", std::string());
    ga.similarity_threshold = params.value("similarity_threshold", 0.8);
    ga.max_findings = params.value("max_findings", 20);
    if (params.contains("focus") && params["focus"].is_array()) {
        ga.focus = params["focus"].get<std::vector<std::string>>();
    }

    git::Analyzer analyzer(provider, indexer);
    git::AnalysisReport report;
    if (!analyzer.analyze(ga, report)) {
        return make_error_response("git_analysis", "git analyze failed");
    }

    // Emit the canonical report shape directly as the tool payload — same
    // serializer the HTTP /git-analyze endpoint uses, and the shape Go's MCP
    // git_analysis tool returns (summary/metrics_issues/.../metadata).
    return make_json_response(git::report_to_json(report, root));
}

// -- register_index_handlers --------------------------------------------------

void register_index_handlers(McpServer& server, MasterIndex* indexer,
                             const WatchStatusSource* watch_status) {
    server.add_tool(
        {"index_stats",
         "📊 Comprehensive index status and health monitoring. Shows "
         "indexing progress, component health, memory usage, and file "
         "watcher status. Use this to diagnose 'index not ready' issues "
         "or understand why searches return empty. Modes: summary, "
         "detailed, progress, health. See 'info index_stats'.",
         {{"mode", "string",
           "Query mode: 'summary' (default), 'detailed', 'progress', "
           "'health'",
           ""},
          {"include_memory", "boolean",
           "Include memory usage statistics (default: false for summary)",
           ""},
          {"include_components", "boolean",
           "Include per-component health (default: false for summary)",
           ""}},
         {}},
        [indexer, watch_status](const nlohmann::json& p) -> ToolResult {
            if (!indexer) {
                return make_unavailable_response(
                    "index_stats", "index not available",
                    "retry shortly; the server is still starting or indexing");
            }
            std::optional<WatchStatus> watch;
            if (watch_status && *watch_status) watch = (*watch_status)();
            return handle_index_stats(p, *indexer, watch);
        },
        // concurrent_ok proof: reads get_stats() (atomics + snapshot
        // counts), path_to_id / get_file_path (atomic file snapshot),
        // content store and tracker stats via const snapshot APIs; progress
        // and the watch backlog are read under their owners' mutexes.
        /*concurrent_ok=*/true);

    server.add_tool(
        {"debug_info",
         "🔬 Deep debug information for troubleshooting index issues. "
         "Shows symbol distribution, type breakdown, reference statistics, "
         "and file-level details. Use when index_stats shows problems or "
         "when relationships return empty. Modes: overview, symbols, "
         "references, types, files. See 'info debug_info'.",
         {{"mode", "string",
           "Debug mode: 'overview' (default), 'symbols', 'references', "
           "'types', 'files'",
           ""},
          {"file_id", "integer", "File ID to debug (for 'files' mode)", ""},
          {"file_path", "string",
           "File path to debug (for 'files' mode)", ""},
          {"max_results", "integer",
           "Maximum results for lists (default: 20)", ""},
          {"verbose", "boolean",
           "Include detailed symbol info (for 'files' mode)", ""}},
         {}},
        [indexer](const nlohmann::json& p) -> ToolResult {
            if (!indexer) {
                return make_unavailable_response(
                    "debug_info", "index not available",
                    "retry shortly; the server is still starting or indexing");
            }
            return handle_debug_info(p, *indexer);
        }
        // exclusive (default): diagnostic dump walks more internals than the
        // audited snapshot read set; not proven snapshot-only.
    );

    server.add_tool(
        {"git_analysis",
         "🔍 Analyze git changes for code quality issues. Compares "
         "new/modified code against the existing codebase to find "
         "duplicates, naming inconsistencies, and function complexity "
         "issues. Scopes: 'staged' (default), 'wip', 'commit', 'range'. "
         "Focus areas: duplicates, naming, metrics. Use before committing "
         "to catch issues early. See 'info git_analysis'.",
         {{"scope", "string",
           "Analysis scope: 'staged' (default), 'wip' (all uncommitted), "
           "'commit' (specific commit), 'range' (commit range)",
           ""},
          {"base_ref", "string",
           "Base git reference for commit/range scope (e.g., 'HEAD~1', "
           "'main')",
           ""},
          {"target_ref", "string",
           "Target git reference for range scope (defaults to HEAD)", ""},
          {"focus", "array",
           "Analysis areas to focus on: 'duplicates', 'naming', 'metrics' "
           "(the default is these three), 'words' (changed names against the "
           "project's dictionary)",
           "string"},
          {"similarity_threshold", "number",
           "Similarity threshold for duplicate detection (0.0-1.0, "
           "default: 0.8)",
           ""},
          {"max_findings", "integer",
           "Maximum findings to return per category (default: 20)", ""}},
         {}},
        [indexer](const nlohmann::json& p) -> ToolResult {
            if (!indexer) {
                return make_unavailable_response(
                    "git_analysis", "index not available",
                    "retry shortly; the server is still starting or indexing");
            }
            return handle_git_analysis(p, *indexer);
        }
        // exclusive (default): shells out to git and analyzes working-tree
        // state; not a snapshot read path.
    );
}

}  // namespace mcp
}  // namespace lci
