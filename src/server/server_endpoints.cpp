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

#include <re2/re2.h>

#include <lci/core/reference_tracker.h>
#include <lci/core/text.h>
#include <lci/pagination.h>
#include <lci/file_info.h>
#include <lci/git/analyzer.h>
#include <lci/git/provider.h>
#include <lci/idcodec.h>
#include <lci/indexing/index_consistency.h>
#include <lci/indexing/master_index.h>
#include <lci/language_map.h>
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

namespace lci {

namespace {

double get_rss_mb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    return 0.0;
#elif defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
    }
    return 0.0;
#else
    std::ifstream statm("/proc/self/statm");
    if (statm.is_open()) {
        long pages = 0;
        statm >> pages;  // first field is total size, second is RSS
        statm >> pages;
        long page_size = sysconf(_SC_PAGESIZE);
        return static_cast<double>(pages * page_size) / (1024.0 * 1024.0);
    }
    return 0.0;
#endif
}

// Live thread count for THIS process, or -1 when the platform offers no
// cheap way to read it. hardware_concurrency() is the CPU count, not the
// number of threads this process actually has running (HTTP worker pool,
// watcher, indexer helpers) -- reporting it under a "Threads:" label is a
// fabricated measurement (karpathy-principles rule 6). On Linux each thread
// (including the main one) owns an entry under /proc/self/task/; macOS asks
// the Mach task for its thread list.
int live_thread_count() {
#if defined(__linux__)
    std::error_code ec;
    int count = 0;
    for (auto it = std::filesystem::directory_iterator("/proc/self/task", ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        ++count;
    }
    if (ec || count == 0) return -1;
    return count;
#elif defined(__APPLE__)
    // task_threads hands back a kernel-allocated port array; release the
    // ports and the array or every /stats call leaks them.
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
        return -1;
    }
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        mach_port_deallocate(mach_task_self(), threads[i]);
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                  count * sizeof(thread_act_t));
    return static_cast<int>(count);
#else
    return -1;
#endif
}

}  // namespace

// -- Endpoint: /ping ----------------------------------------------------------

void IndexServer::handle_ping(const httplib::Request& /*req*/,
                               httplib::Response& res) {
    auto elapsed = std::chrono::steady_clock::now() - start_time_;
    double uptime = std::chrono::duration<double>(elapsed).count();

    std::string bid = build_id_override_.empty() ? build_id()
                                                 : build_id_override_;

    nlohmann::json j;
    j["uptime_seconds"] = uptime;
    j["version"] = kVersion;
    j["build_id"] = bid;
    // The project root this server actually serves. Socket names are a
    // 31-hash of the root (a 1000-slot port window on Windows), so two
    // roots CAN collide on one address; without this field a client that
    // reached "a" server had no way to notice it was someone else's, and
    // silently searched the wrong project.
    j["root"] = config_.project.root;
    j["api_version"] = kHttpApiVersion;
    json_response(res, j);
}

// -- Endpoint: /status --------------------------------------------------------

void IndexServer::handle_status(const httplib::Request& /*req*/,
                                 httplib::Response& res) {
    bool active = indexing_active_.load(std::memory_order_acquire);
    const bool ready = serving();

    int fc = 0;
    int sc = 0;
    if (ready) {
        auto stats = indexer_->get_stats();
        fc = stats.total_files;
        sc = stats.total_symbols;
    }

    // Live indexing progress. Reads through MasterIndex::get_progress
    // which atomically forwards to the active pipeline's
    // ProgressTracker (lock-free hot path) when a run is in flight, or
    // returns an idle/zero snapshot otherwise. Polling /status during
    // a long index reports increasing files_scanned without racing the
    // pipeline writer.
    auto progress = indexer_->get_progress();
    auto phase_to_string =
        [](MasterIndex::IndexingPhase phase) -> const char* {
            switch (phase) {
                case MasterIndex::IndexingPhase::Scanning: return "scanning";
                case MasterIndex::IndexingPhase::Indexing: return "indexing";
                case MasterIndex::IndexingPhase::Merging:  return "merging";
                case MasterIndex::IndexingPhase::Idle:     return "idle";
            }
            return "idle";
        };

    nlohmann::json indexing_progress;
    indexing_progress["phase"] = phase_to_string(progress.phase);
    indexing_progress["files_scanned"] = progress.files_scanned;
    indexing_progress["files_total"] = progress.files_total;
    indexing_progress["percent_complete"] = progress.percent_complete;
    indexing_progress["elapsed_ms"] = progress.elapsed_ms;

    nlohmann::json j;
    j["ready"] = ready;
    j["file_count"] = fc;
    j["symbol_count"] = sc;
    j["indexing_active"] = active;
    j["progress"] = ready ? 1.0 : 0.0;
    j["indexing_progress"] = std::move(indexing_progress);
    // Feature detection for third-party clients (docs/INTEGRATION.md).
    j["api_version"] = kHttpApiVersion;
    nlohmann::json routes = nlohmann::json::array();
    for (auto r : kHttpRoutes) routes.push_back(std::string(r));
    j["routes"] = std::move(routes);
    if (std::string error = index_error(); !error.empty()) {
        j["error"] = std::move(error);
    }
    json_response(res, j);
}

// -- Endpoint: /symbol --------------------------------------------------------

void IndexServer::handle_symbol(const httplib::Request& req,
                                 httplib::Response& res) {
    if (!require_ready(res)) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const nlohmann::json::exception&) {
        error_response(res, 400, "invalid JSON body");
        return;
    }

    uint64_t symbol_id = 0;
    std::string decode_error;
    if (!server_request::require_object(body, decode_error) ||
        !server_request::optional_field(body, "symbol_id", symbol_id,
                                        decode_error)) {
        error_response(res, 400, decode_error);
        return;
    }
    if (symbol_id == 0) {
        error_response(res, 400, "symbol_id is required");
        return;
    }

    auto rt_snap = indexer_->ref_tracker().pin();
    auto sym = rt_snap->get_enhanced_symbol(symbol_id);
    if (sym == nullptr) {
        error_response(res, 404, "symbol not found");
        return;
    }

    nlohmann::json j;
    j["symbol"]["name"] = sym->symbol.name;
    j["symbol"]["type"] = std::string(to_string(sym->symbol.type));
    j["symbol"]["file_id"] = sym->symbol.file_id;
    j["symbol"]["line"] = sym->symbol.line;
    j["symbol"]["signature"] = sym->signature;
    j["symbol"]["is_exported"] = sym->is_exported;
    j["symbol"]["doc_comment"] = sym->doc_comment;
    json_response(res, j);
}

// -- Endpoint: /fileinfo ------------------------------------------------------

void IndexServer::handle_fileinfo(const httplib::Request& req,
                                   httplib::Response& res) {
    if (!require_ready(res)) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const nlohmann::json::exception&) {
        error_response(res, 400, "invalid JSON body");
        return;
    }

    unsigned file_id_raw = 0;
    std::string decode_error;
    if (!server_request::require_object(body, decode_error) ||
        !server_request::optional_field(body, "file_id", file_id_raw,
                                        decode_error)) {
        error_response(res, 400, decode_error);
        return;
    }
    auto file_id = static_cast<FileID>(file_id_raw);
    if (file_id == 0) {
        error_response(res, 400, "file_id is required");
        return;
    }

    auto path = indexer_->get_file_path(file_id);
    if (path.empty()) {
        error_response(res, 404, "file not found");
        return;
    }

    auto rt_snap = indexer_->ref_tracker().pin();
    auto symbols = rt_snap->get_file_enhanced_symbols(file_id);

    nlohmann::json j;
    j["file_info"]["file_id"] = file_id;
    j["file_info"]["path"] = path;
    j["file_info"]["symbol_count"] = static_cast<int>(symbols.size());
    json_response(res, j);
}

// -- Endpoint: /shutdown ------------------------------------------------------

void IndexServer::handle_shutdown(const httplib::Request& req,
                                   httplib::Response& res) {
    bool force = false;
    try {
        auto body = nlohmann::json::parse(req.body);
        force = body.value("force", false);
    } catch (const nlohmann::json::exception&) {
        // Empty/absent body means a plain graceful shutdown.
    }

    nlohmann::json j;
    j["success"] = true;
    j["message"] = "Server shutting down";
    json_response(res, j);

    // Trigger shutdown after the response flushes. Owned (not detached) and
    // joined in shutdown()/dtor, so it can never outlive this server and touch
    // freed members. CAS guards a single spawn across concurrent /shutdown
    // requests (a second request must not overwrite a joinable thread).
    bool expected = false;
    if (shutdown_triggered_.compare_exchange_strong(expected, true)) {
        shutdown_trigger_ = std::thread([this, force, torn_down = torn_down_,
                                         others = others_running_] {
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            // The single self-stop gate: clears running_ (the CLI serve
            // loop exits on !is_running()), stops the listener through
            // stop_listener_once(), raises shutdown_requested_, and fires
            // self_stop_cb_ so an owner that cannot poll (the MCP-host
            // stdio loop blocked in getline) exits instead of keeping the
            // full index resident as a zombie. A bare svr_.stop() here
            // raced owner teardown into httplib's debug assert and left
            // the callback unfired.
            request_self_stop("remote shutdown requested");
            if (force) {
                // force means "guarantee this process dies": arm a watchdog
                // that exits hard after a grace window. A healthy server
                // tears down and exits normally well within it; only a hung
                // teardown reaches the _Exit. Detaching is safe here — the
                // watchdog captures nothing and touches no members, so it
                // cannot use-after-free (unlike the trigger thread itself,
                // which is owned and joined for exactly that reason).
                std::thread([torn_down, others] {
                    std::this_thread::sleep_for(std::chrono::seconds{5});
                    // Another root in this process may still be served: then
                    // even a teardown that hangs costs only this server.
                    while (others != nullptr) {
                        if (torn_down->load(std::memory_order_acquire)) return;
                        if (others->load(std::memory_order_acquire) == 0) break;
                        std::this_thread::sleep_for(std::chrono::seconds{1});
                    }
                    // Non-zero: reaching this line means teardown HUNG and
                    // the watchdog killed the process. Exiting 0 here made
                    // a hung teardown indistinguishable from a clean exit
                    // for anything watching the exit status.
                    std::_Exit(1);
                }).detach();
            }
        });
    }
}

// -- Endpoint: /reindex -------------------------------------------------------

void IndexServer::handle_reindex(const httplib::Request& req,
                                  httplib::Response& res) {
    // A server that has decided to stop (self-stop, /shutdown in flight)
    // must refuse: the swap below would cancel-and-join the new run
    // immediately AFTER the lambda already cleared the engine and the
    // index, leaving a permanently bricked server (engine null,
    // indexing_active_ stuck true, every endpoint 503).
    if (!running_.load(std::memory_order_acquire)) {
        error_response(res, 503, "server is shutting down");
        return;
    }

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const nlohmann::json::exception&) {
        body = nlohmann::json::object();
    }

    // The path is client-controlled and an accepted request tears down and
    // rebuilds the live index, so validate it BEFORE touching any state:
    // wrong type or non-object body is a 400, a nonexistent path is a 400
    // (it used to "succeed" by publishing an EMPTY engine with ready:true),
    // and anything outside the project root is a 400 (the server must never
    // replace the project's index with an arbitrary directory's).
    if (!body.is_object()) {
        error_response(res, 400, "JSON body must be an object");
        return;
    }
    std::string root_path;
    std::string decode_error;
    if (!server_request::optional_string(body, "path", root_path,
                                         decode_error)) {
        error_response(res, 400, decode_error);
        return;
    }
    if (root_path.empty()) {
        root_path = config_.project.root;
    }
    {
        std::error_code ec;
        const auto target = std::filesystem::weakly_canonical(root_path, ec);
        if (ec || !std::filesystem::exists(target)) {
            error_response(res, 400,
                           "reindex path does not exist: " + root_path);
            return;
        }
        const auto root =
            std::filesystem::weakly_canonical(config_.project.root, ec);
        if (ec) {
            error_response(res, 500, "project root is not resolvable");
            return;
        }
        if (!server_request::is_within_root(root, target)) {
            error_response(res, 400,
                           "reindex path is outside the project root: " +
                               root_path);
            return;
        }
        root_path = target.string();
    }

    // Atomically cancel any prior in-flight indexing run and install
    // the fresh one. Without atomic cancel-and-replace, two concurrent
    // reindex requests would race: both could observe an empty slot
    // and try to install their own thread, terminating the process on
    // the second assignment to a joinable thread. swap_indexing_thread
    // serialises this on `indexing_thread_mu_`.
    //
    // `indexing_active_` is set to true *before* the swap so observers
    // never see a transient false between "cancelled prior run" and
    // "started new run". The lambda only clears it when the run reaches
    // completion (either by publishing a new search engine or by
    // observing shutdown); a cancelled run leaves the flag set so the
    // successor thread covers it.
    indexing_active_.store(true, std::memory_order_release);
    set_index_error({});
    swap_indexing_thread([this, root_path] {
        // The previously published engine stays published for the whole
        // run. `search_engine_` is the readiness flag `require_ready` tests
        // and the engine /search runs on, and index_directory() keeps the
        // old generation readable, so nulling it here made every read route
        // answer 503 until the run committed.
        //
        // No indexer_->clear() here: index_directory() opens its own bulk
        // window and keeps the previously published generation readable
        // for the whole run; a pre-clear publishes empty snapshots up
        // front (the caller-audit defect from karpathy-principles rule 3).
        //
        // Two consequences of dropping the pre-clear, both intentional:
        //   * file_content_store_ is left intact. index_directory() never
        //     clears it either (it only retains survivors after the new
        //     generation is live), because queries resolving FileIDs
        //     against the still-published old generation need content
        //     for the whole run. A pre-clear would have emptied it and
        //     made the old generation unreadable — exactly the blackout
        //     this removes.
        //   * processed_files_ / total_files_ are NOT reset here. S1 moved
        //     them off index_directory()'s entry onto the commit path
        //     (master_index.cpp stores them from pipeline progress), so the
        //     caller's clear() was the only thing zeroing them on this
        //     path. Deliberate choice: /status reports the PRIOR
        //     generation's counts for the run's duration, consistent with
        //     S1's intent that readers see the old generation coherently
        //     until the single commit swaps it; the new counts land
        //     atomically with that commit.

        // Again: an engine published since, for an earlier build, cleared it.
        indexing_active_.store(true, std::memory_order_release);

        std::string error;
        const bool indexed = run_build(
            [&] { return indexer_->index_directory(root_path); }, error);

        // Also when superseded: the successor scans for a while, and half a
        // generation must not be served meanwhile.
        if (indexer_->incomplete()) publish_engine(nullptr);

        // Bail out (without clearing indexing_active_) if a successor
        // reindex superseded us — the successor is responsible for
        // clearing the flag once it publishes its own engine. If the
        // server is shutting down, clear the flag so /status is
        // accurate during the brief window before the server exits.
        if (indexer_->stop_requested()) {
            return;
        }
        if (!indexed) {
            // The scan refused the corpus, the build threw, or another bulk
            // run holds an externally managed index. The previous generation
            // is untouched, unless the build threw while it wrote the new
            // one: keep serving it and say so, loudly. An engine published
            // over an incomplete index serves nothing, so the reason counts.
            if (!engine_published() || indexer_->incomplete()) {
                set_index_error(std::move(error));
                return;
            }
            std::fprintf(stderr,
                         "lci-server: reindex of %s: %s; keeping the previous "
                         "index\n",
                         root_path.c_str(), error.c_str());
            indexing_active_.store(false, std::memory_order_release);
            return;
        }
        if (!running_.load(std::memory_order_acquire)) {
            indexing_active_.store(false, std::memory_order_release);
            return;
        }

        // A search may still hold the engine this replaces; the shared_ptr
        // slot frees it when that search returns.
        publish_engine(std::make_shared<SearchEngine>(*indexer_));
        indexing_active_.store(false, std::memory_order_release);
    });

    nlohmann::json j;
    j["success"] = true;
    j["message"] = "Re-indexing started for " + root_path;
    json_response(res, j);
}

// -- Endpoint: /stats ---------------------------------------------------------

void IndexServer::handle_stats(const httplib::Request& /*req*/,
                                httplib::Response& res) {
    if (!require_ready(res)) return;

    auto stats = indexer_->get_stats();
    auto elapsed = std::chrono::steady_clock::now() - start_time_;
    double uptime = std::chrono::duration<double>(elapsed).count();

    nlohmann::json j;
    j["file_count"] = stats.total_files;
    j["symbol_count"] = stats.total_symbols;
    j["index_size_bytes"] =
        static_cast<int64_t>(indexer_->index_size_bytes());
    j["build_duration_ms"] = stats.indexing_time_ns / 1'000'000;
    j["memory_rss_mb"] = get_rss_mb();
    // Field is omitted (not zeroed) when the platform has no cheap live
    // thread count -- see live_thread_count().
    if (int threads = live_thread_count(); threads >= 0) {
        j["num_threads"] = threads;
    }
    j["uptime_seconds"] = uptime;
    json_response(res, j);
}

// -- Endpoint: /validate ------------------------------------------------------

void IndexServer::handle_validate(const httplib::Request& /*req*/,
                                  httplib::Response& res) {
    if (!require_ready(res)) return;

    const IndexConsistencyReport report = indexer_->check_consistency();
    nlohmann::json checks = nlohmann::json::array();
    for (const auto& c : report.checks) {
        checks.push_back({{"name", c.name},
                          {"checked", c.checked},
                          {"violations", c.violations}});
    }
    nlohmann::json j;
    j["checks"] = std::move(checks);
    j["violation_count"] = report.total_violations();
    j["violation_samples"] = report.samples;
    json_response(res, j);
}

// -- Endpoint: /tree ----------------------------------------------------------

void IndexServer::handle_tree(const httplib::Request& req,
                               httplib::Response& res) {
    if (!require_ready(res)) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const nlohmann::json::exception&) {
        error_response(res, 400, "invalid JSON body");
        return;
    }

    std::string function_name;
    std::string exclude;
    int max_depth = 0;
    std::string decode_error;
    if (!server_request::require_object(body, decode_error) ||
        !server_request::optional_string(body, "function_name",
                                         function_name, decode_error) ||
        !server_request::optional_string(body, "exclude", exclude,
                                         decode_error) ||
        !server_request::optional_field(body, "max_depth", max_depth,
                                        decode_error)) {
        error_response(res, 400, decode_error);
        return;
    }
    if (function_name.empty()) {
        error_response(res, 400, "function_name is required");
        return;
    }

    // Find the symbol by name
    auto rt_snap = indexer_->ref_tracker().pin();
    auto symbols = rt_snap->find_symbols_by_name(function_name);
    if (symbols.empty()) {
        nlohmann::json j;
        j["error"] = "function not found: " + function_name;
        json_response(res, j);
        return;
    }

    // A function with a body, then one without, then a type or variable.
    const auto rank = [](const EnhancedSymbol& s) {
        const SymbolType type = s.symbol.type;
        const bool callable = type == SymbolType::Function ||
                              type == SymbolType::Method ||
                              type == SymbolType::Constructor;
        return !callable ? 2 : s.symbol.declaration_only ? 1 : 0;
    };
    std::stable_sort(symbols.begin(), symbols.end(),
                     [&](const auto& a, const auto& b) {
                         return rank(*a) < rank(*b);
                     });
    const auto& sym = symbols[0];
    std::function<bool(const EnhancedSymbol&)> leave_out;
    RE2::Options quiet;
    quiet.set_log_errors(false);
    const RE2 excluded_files(exclude, quiet);
    if (!excluded_files.ok()) {
        error_response(res, 400, "invalid exclude regex: " + excluded_files.error());
        return;
    }
    if (!exclude.empty()) {
        leave_out = [&](const EnhancedSymbol& s) {
            return RE2::PartialMatch(
                std::string(relative_to_root(
                    indexer_->get_file_path(s.symbol.file_id),
                    config_.project.root)),
                excluded_files);
        };
    }
    auto tree = indexer_->ref_tracker().build_function_tree(
        sym->id, max_depth > 0 ? max_depth : 10, leave_out);

    // Serialize tree recursively. Go's tree node shape also carried
    // node_type/dependent_count/edit_risk_score/impact_radius/annotations/
    // safety_notes/stability_tags; no analyzer in the C++ port ever computes
    // them, so they were emitted as hardcoded 0/null (karpathy-principles
    // rule 6, fabricated measurement) and are dropped rather than kept as
    // stubs.
    std::function<int(const FunctionTreeNode&)> count_nodes;
    count_nodes = [&](const FunctionTreeNode& node) -> int {
        int n = 1;
        for (const auto& child : node.children) {
            n += count_nodes(child);
        }
        return n;
    };

    // Normalize file_path to relative-to-project-root so tree paths
    // match what /search and /git-analyze emit.
    auto rel_tree_path = [&](const std::string& p) -> std::string {
        if (p.empty()) return p;
        std::filesystem::path abs_path(p);
        if (!abs_path.is_absolute()) return p;
        std::error_code ec;
        auto rel = std::filesystem::relative(abs_path,
                                             config_.project.root, ec);
        if (ec || rel.empty()) return p;
        return rel.generic_string();
    };

    std::function<nlohmann::json(const FunctionTreeNode&, int)> serialize_node;
    serialize_node = [&](const FunctionTreeNode& node, int depth) -> nlohmann::json {
        nlohmann::json nj;
        nj["name"] = node.name;
        nj["line"] = node.line;
        nj["depth"] = depth;
        // Resolve file_path from the node's file_id so CLI consumers can
        // render `[path:line]` annotations and look up per-symbol metrics
        // via /browse-file. Empty string for unresolved nodes (root with
        // no symbol bound, recursion guards, etc.).
        nj["file_path"] =
            node.file_id != 0
                ? rel_tree_path(indexer_->get_file_path(node.file_id))
                : "";
        nj["dependency_count"] = static_cast<int>(node.children.size());

        nlohmann::json children = nlohmann::json::array();
        for (const auto& child : node.children) {
            children.push_back(serialize_node(child, depth + 1));
        }
        nj["children"] = children;
        // What this function calls and `children` does not show.
        const auto name = [&](const char* key,
                              const std::vector<std::string>& calls) {
            if (!calls.empty()) nj[key] = calls;
        };
        name("unplaced_calls", node.unplaced_calls);
        name("shown_elsewhere", node.shown_elsewhere);
        name("below_max_depth", node.below_max_depth);
        name("excluded", node.excluded);
        return nj;
    };

    int total_nodes = count_nodes(tree) - 1;  // exclude root from count

    nlohmann::json options;
    options["agent_mode"] = false;
    options["compact"] = false;
    options["exclude_pattern"] = exclude;
    options["max_depth"] = max_depth;
    options["show_lines"] = false;

    nlohmann::json tree_j;
    tree_j["root"] = serialize_node(tree, 0);
    tree_j["root_function"] = function_name;
    tree_j["max_depth"] = max_depth;
    tree_j["options"] = options;
    tree_j["total_nodes"] = total_nodes;
    // The other functions of that name, each with a tree of its own.
    nlohmann::json others = nlohmann::json::array();
    for (size_t i = 1; i < symbols.size(); ++i) {
        if (rank(*symbols[i]) == 2) break;
        others.push_back(
            rel_tree_path(indexer_->get_file_path(symbols[i]->symbol.file_id)) +
            ":" + std::to_string(symbols[i]->symbol.line));
    }
    if (!others.empty()) tree_j["other_definitions"] = std::move(others);

    nlohmann::json j;
    j["tree"] = tree_j;
    json_response(res, j);
}

// -- Endpoint: /git-analyze ---------------------------------------------------

void IndexServer::handle_git_analyze(const httplib::Request& req,
                                       httplib::Response& res) {
    if (!require_ready(res)) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const nlohmann::json::exception&) {
        error_response(res, 400, "invalid JSON body");
        return;
    }

    auto scope = body.value("scope", "");
    if (scope.empty()) {
        error_response(res, 400, "scope is required");
        return;
    }

    git::Provider provider;
    if (!git::Provider::create(config_.project.root, provider)) {
        // Absent precondition, not a request error: 200 with an explicit
        // not-applicable payload, matching the MCP git surfaces.
        nlohmann::json na;
        na["available"] = false;
        na["reason"] = "not a git repository";
        json_response(res, na);
        return;
    }

    git::AnalysisParams params = git::AnalysisParams::defaults();
    if (auto parsed = git::parse_analysis_scope(scope)) {
        params.scope = *parsed;
    } else {
        error_response(res, 400, "invalid scope");
        return;
    }

    params.base_ref = body.value("base_ref", "");
    params.target_ref = body.value("target_ref", "");
    params.similarity_threshold = body.value("similarity_threshold", 0.8);
    params.max_findings = body.value("max_findings", 20);
    if (body.contains("focus") && body["focus"].is_array()) {
        params.focus = body["focus"].get<std::vector<std::string>>();
    }

    git::Analyzer analyzer(provider, *indexer_);
    git::AnalysisReport report;
    if (!analyzer.analyze(params, report)) {
        error_response(res, 500, "git analyze failed");
        return;
    }

    nlohmann::json j;
    j["report"] = git::report_to_json(report, config_.project.root);
    json_response(res, j);
}

}  // namespace lci
