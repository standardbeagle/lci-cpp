#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <lci/config.h>
#include <lci/core/atomic_shared_ptr.h>
#include <lci/types.h>

namespace lci {

class MasterIndex;
class SearchEngine;
class WatchPipeline;
struct WatchStatus;

// -- Socket path helpers ------------------------------------------------------

/// The one per-user directory (0700) holding every lci server socket and the
/// instance registry: $XDG_RUNTIME_DIR/lci, else /tmp/lci-<uid>. Never derived
/// from TMPDIR, so every caller of one root finds the same server whatever its
/// environment, and the socket path always fits sun_path.
std::string user_runtime_dir();

#ifndef _WIN32
/// The choice user_runtime_dir() makes, with its inputs explicit for tests:
/// `<xdg_runtime_dir>/lci` when that dir is short and the caller's, else
/// `<fixed_base>/lci-<uid>`, else `<temp_base>/lci-<uid>`. A candidate is used
/// only if it is a real directory (not a symlink) owned by the caller whose
/// mode is 0700 after chmod. Throws std::runtime_error when no candidate
/// passes: another local user who pre-creates the fixed path must not get the
/// sockets and registry files of this one.
std::string select_user_runtime_dir(const char* xdg_runtime_dir,
                                    const std::filesystem::path& fixed_base,
                                    const std::filesystem::path& temp_base);
#endif

/// Returns the default Unix socket path for the LCI server.
std::string get_socket_path();

/// Returns a project-specific socket path based on the root directory.
/// Allows multiple servers for different projects simultaneously.
std::string get_socket_path_for_root(const std::string& root);

// -- Build ID -----------------------------------------------------------------

/// Returns the build ID (compile-time timestamp hash).
/// Used for stale-server detection.
std::string build_id();

// -- Instance registry --------------------------------------------------------

/// One live server, as published in the per-user instance registry by
/// IndexServer::enable_instance_registry.
struct ServerInstance {
    uint32_t pid{};
    std::string address;     // socket path (POSIX) or host:port (Windows)
    std::string root;        // project root this server indexes
    std::string entry_path;  // registry file backing this entry
    std::filesystem::file_time_type last_activity{};
    bool root_exists{};      // false once the indexed root is deleted
    bool shares_process{};   // its process serves other worktrees too
};

/// Enumerates this user's live servers registered under `dir`, ordered
/// least-recently-active first (the eviction order).
///
/// A server that no longer answers /ping is not reported and its registry
/// entry is removed: an entry outliving its process is litter, not a server.
/// The entry of a server that is still starting stays.
/// `exclude_entry`, when non-empty, skips one entry path so a caller can omit
/// itself.
std::vector<ServerInstance> list_server_instances(
    const std::string& dir, const std::string& exclude_entry = {});

// -- HTTP API version -----------------------------------------------------------

/// Version of the per-root HTTP API, reported as `api_version` by /ping and
/// /status so third-party clients can feature-detect routes instead of
/// parsing `version`. Bump it when a route is ADDED or a response field
/// changes meaning; additive fields on an existing route do not bump it.
/// docs/INTEGRATION.md records what each version introduced.
///   1 — /summary and /modules; api_version and routes on /status.
inline constexpr int kHttpApiVersion = 1;

/// Every POST route the index server registers (GET aliases exist for
/// /ping, /status and /stats). /status echoes it as `routes`;
/// ServerTest.StatusRoutesAreAllRegistered holds it to register_handlers.
inline constexpr std::array<std::string_view, 24> kHttpRoutes = {
    "/browse-file",    "/callers",      "/changed", "/definition", "/dict",
    "/fileinfo",
    "/git-analyze",    "/inspect-symbol", "/list-symbols", "/mcp", "/modules",
    "/ping",           "/references",   "/reindex", "/search",     "/show",
    "/shutdown",       "/stats",        "/status",  "/summary",    "/symbol",
    "/tree",           "/validate",     "/worktree"};

/// How long `lci shutdown` waits for a server to exit. Longer than the 5 s
/// after which a forced shutdown ends a process whose teardown hangs.
inline constexpr std::chrono::milliseconds kServerExitLimit{10000};

/// What the registry in `dir` says about the server on `address`, read from its
/// own entry: no server is asked. Only the address is set if there is no entry.
ServerInstance registered_instance(const std::string& dir,
                                   const std::string& address);

/// The memory this process holds, in MB, after giving freed memory back to
/// the system if it is more than `cap_mb`. -1 when the platform does not say.
long own_memory_mb(int cap_mb);

/// Waits until the server behind `inst` is gone: it no longer answers and has
/// given its address back, which the last server of a `lci server` process does
/// by the exit of that process. A server stops answering first and tears down
/// afterwards (it ends a running index build), so silence alone does not mean
/// that its address is free. `asked` is when it accepted the request to stop:
/// a server that is up for less time than since then is a successor. False when
/// `limit`, counted from `asked`, passes first; it looks at least once.
bool wait_for_server_exit(const ServerInstance& inst,
                          std::chrono::steady_clock::time_point asked,
                          std::chrono::milliseconds limit = kServerExitLimit);

// -- JSON request/response types ----------------------------------------------

struct PingResponse {
    double uptime_seconds{};
    std::string version;
    std::string build_id_value;
    // Project root the answering server serves. Empty when talking to an
    // older binary that predates the field.
    std::string root;
    // kHttpApiVersion of the answering server; 0 from a binary that
    // predates the field (no /summary, /modules).
    int api_version{};
};

struct IndexStatus {
    bool ready{};
    int file_count{};
    int symbol_count{};
    bool indexing_active{};
    double progress{};
    // Live in-flight counters from the server's indexing_progress block.
    // file_count/progress stay 0 until the index is ready, so these are the
    // only fields that advance during a long initial index — stall detection
    // must key on them.
    int files_scanned{};
    int percent_complete{};
    std::string phase;
    std::string error;
};

struct SearchRequest {
    std::string pattern;
    int max_results{};
    bool case_insensitive{};
    bool declaration_only{};
};

struct GetSymbolRequest {
    uint64_t symbol_id{};
};

struct GetFileInfoRequest {
    uint32_t file_id{};
};

struct ShutdownRequest {
    bool force{};
};

struct ShutdownResponse {
    bool success{};
    std::string message;
};

struct ReindexRequest {
    std::string path;
};

struct ReindexResponse {
    bool success{};
    std::string message;
};

struct DefinitionRequest {
    std::string pattern;
    int max_results{};
};

struct DefinitionLocation {
    std::string name;
    std::string type;
    std::string file_path;
    int line{};
    int column{};
    std::string signature;
    std::string doc_comment;
    /// The body is elsewhere: a prototype, or a method of an interface.
    bool declaration{};
};

struct DefinitionList {
    std::vector<DefinitionLocation> definitions;
    /// All there are in the index; more than are listed when a limit cut them.
    int total{};
};

struct ReferencesRequest {
    std::string pattern;
    int max_results{};
};

struct ReferenceLocation {
    std::string file_path;
    int line{};
    int column{};
    std::string context;
    std::string match_text;
};

struct TreeRequest {
    std::string function_name;
    int max_depth{};
    bool show_lines{};
    bool compact{};
    std::string exclude;
    bool agent_mode{};
};

struct GitAnalyzeRequest {
    std::string scope;
    std::string base_ref;
    std::string target_ref;
    std::vector<std::string> focus;
    // Unset leaves the server's default.
    std::optional<double> similarity_threshold;
    int max_findings{};
};

struct ListSymbolsRequest {
    std::string kind;
    std::string file;       // part of the path
    std::string file_glob;  // see glob_match_path_or_basename
    std::optional<bool> exported;
    std::string name;
    std::string receiver;
    std::optional<int> min_complexity;
    std::optional<int> max_complexity;
    std::optional<int> min_params;
    std::optional<int> max_params;
    std::string flags;
    std::string sort;
    int max{};
    int offset{};
    std::string include;
    std::string levels;  // see Level; empty for the older fields
};

struct ListSymbolsEntry {
    std::string name;
    std::string type;
    std::string file;
    int line{};
    std::string object_id;
    bool is_exported{};
    std::string signature;
    int complexity{};
    int parameter_count{};
    std::string receiver_type;
    int incoming_refs{};
    int outgoing_refs{};
    std::vector<std::string> callers;
    std::vector<std::string> callees;
};

struct InspectSymbolRequest {
    std::string name;
    std::string id;
    std::string file;
    std::string type;
    std::string include;
    std::string levels;  // see Level; empty for the older fields
    bool rows{};  // As in a list of many: ElementLevels::Detail::Row.
    int max_depth{};
};

struct TypeHierarchyEntry {
    std::vector<std::string> implements;
    std::vector<std::string> implemented_by;
    std::vector<std::string> extends;
    std::vector<std::string> extended_by;

    bool empty() const {
        return implements.empty() && implemented_by.empty() &&
               extends.empty() && extended_by.empty();
    }
};

struct InspectSymbolEntry {
    std::string name;
    std::string object_id;
    std::string type;
    std::string file;
    int line{};
    bool is_exported{};
    std::string signature;
    std::string doc_comment;
    int complexity{};
    int parameter_count{};
    std::string receiver_type;
    std::vector<std::string> function_flags;
    std::vector<std::string> variable_flags;
    std::vector<std::string> callers;
    std::vector<std::string> callees;
    std::optional<TypeHierarchyEntry> type_hierarchy;
    std::vector<std::string> scope_chain;
    int incoming_refs{};
    int outgoing_refs{};
    std::vector<std::string> annotations;
};

struct BrowseFileRequest {
    std::string file;
    std::string at;  // a commit; empty for the files as they are
    std::optional<int> file_id;
    std::string kind;
    std::optional<bool> exported;
    std::string sort;
    int max{};
    std::string include;
    std::string levels;  // see Level; empty for the older fields
    bool locals{};
    bool show_imports{};
    bool show_stats{};
    /// XXH64 of the content the caller holds, as 16 hex digits. An index that
    /// holds other content answers with an error.
    std::string if_content_hash;
};

struct BrowseFileInfoEntry {
    std::string path;
    int file_id{};
    std::string language;
};

struct FileStatsEntry {
    int symbol_count{};
    int function_count{};
    int type_count{};
    double avg_complexity{};
    int max_complexity{};
    int exported_count{};
};

struct StatsResponse {
    int file_count{};
    int symbol_count{};
    int64_t index_size_bytes{};
    int64_t build_duration_ms{};
    double memory_rss_mb{};
    /// Live thread count for the server process, or -1 when the platform
    /// offers no cheap way to read it (never a fabricated stand-in like
    /// hardware_concurrency()).
    int num_threads = -1;
    double uptime_seconds{};
    int64_t search_count{};
    double avg_search_time_ms{};
    std::string error;
};

// -- IndexServer --------------------------------------------------------------

/// Concurrency caps for the HTTP listener's task queue.
///
/// The /mcp bridge parks one worker per stdio client inside the handler for
/// the whole index warmup (WarmupLatch::wait), so the worker pool must
/// outnumber the largest plausible set of parked bridge calls or /ping and
/// /shutdown go mute behind them — observed: >=8 parked bridge calls during
/// indexing silenced both on the default 8-worker pool.
///
/// kMaxQueuedRequests is THE concurrency cap: connections waiting for a
/// worker beyond it are refused at enqueue (httplib closes the socket —
/// fail fast) instead of queueing without bound.
/// kMinServerWorkerThreads sizes the pool at twice the cap so a full cap's
/// worth of parked long-poles still leaves workers free for liveness
/// traffic; the actual pool is max(hardware_concurrency, this).
inline constexpr size_t kMaxQueuedRequests = 32;
inline constexpr size_t kMinServerWorkerThreads = 2 * kMaxQueuedRequests;

/// HTTP server on a Unix domain socket (loopback TCP on Windows). Routes are
/// registered in register_handlers and documented in http-socket-api.mdx.
///
/// Wraps a MasterIndex and optional SearchEngine, exposing index queries
/// and lifecycle management over HTTP/JSON.
///
/// Thread safety: read handlers are lock-free — the engine pointer is an
/// atomic publication flag and index reads go through MasterIndex's RCU
/// snapshots (karpathy-principles rule 3). Mutexes remain on the write
/// side only (engine handoff, indexing-thread swap, lifecycle). The server
/// itself is thread-safe via cpp-httplib's internal thread pool.
struct CommitIndex;
class CommitIndexes;

class IndexServer {
  public:
    /// Creates a server that owns its own index (starts indexing on Start).
    explicit IndexServer(const Config& config);

    /// Creates a server with an externally-managed index and search engine.
    IndexServer(const Config& config,
                MasterIndex& indexer,
                SearchEngine* search_engine);

    ~IndexServer();

    IndexServer(const IndexServer&) = delete;
    IndexServer& operator=(const IndexServer&) = delete;

    /// Sets a custom socket path (for testing).
    void set_socket_path(const std::string& path);

    /// Returns the socket path this server uses.
    std::string socket_path() const;

    /// Sets a build ID override (for testing).
    void set_build_id_override(const std::string& id);

    /// Opts this server into the cross-process instance registry rooted at
    /// `dir`: on start it publishes a registry file (mtime = last activity)
    /// and evicts least-recently-active peer servers beyond
    /// config.server.max_instances. Off by default so embedded/test servers
    /// never touch — or evict — the user's real servers in the system temp
    /// dir; the CLI server path enables it with the system temp dir.
    void enable_instance_registry(const std::string& dir);

    /// Test hook: the lifecycle reaper's check interval (500 ms) and its idle
    /// timeout (config.server.idle_timeout_sec, whole seconds), so that a test
    /// sees an idle exit without waiting out real seconds. A zero timeout
    /// disables idle exit, as in the config. Call before start().
    void set_reaper_timing_for_test(std::chrono::milliseconds tick,
                                    std::chrono::milliseconds idle_timeout);

    /// Publishes (or clears, with nullptr) an externally-built SearchEngine
    /// on a server constructed with an externally-managed index. Until an
    /// engine is published the server answers 503 "still indexing"; /status
    /// reports the external build via indexing_active. The engine must
    /// outlive the server or be cleared before it is destroyed.
    void set_search_engine(SearchEngine* engine);

    /// Installs the MCP dispatcher behind POST /mcp: one JSON-RPC message
    /// in, one wire response line out ("" = notification, answered 204).
    /// Unset ⇒ /mcp answers 501, which `lci mcp` reads as "this server
    /// cannot host MCP; run in-process". The dispatcher is responsible for
    /// its own readiness blocking and serialization (McpServer::
    /// dispatch_wire provides both).
    void set_mcp_dispatcher(std::function<std::string(const std::string&)> d);

    /// This server is one of several in its process: whoever holds them keeps
    /// the process within its memory, a forced /shutdown ends the process only
    /// if this server's own teardown hangs while `running`, how many of them
    /// are not being stopped, is zero, and for eviction the servers of a
    /// process count as one. Set before start().
    void share_process(std::shared_ptr<const std::atomic<int>> running) {
        others_running_ = std::move(running);
    }

    /// shutdown() leaves the address claimed, so that nobody takes this server
    /// for gone while its process still runs: the exit of the process gives
    /// the address back, or release_address() if the process goes on. Windows
    /// has no such claim. Set before start().
    void keep_address_after_shutdown() { keeps_address_ = true; }

    /// Gives the address of a server that has been shut down to a successor.
    void release_address();

    /// Starts with few worker threads and adds one, up to the usual number,
    /// when a request finds none free; they stay. Set before start().
    void idle_with_few_workers() { few_idle_workers_ = true; }

    /// Installs the handler of POST /worktree: it gets the request body, has
    /// this process serve another worktree, and returns why not, or nothing.
    /// Unset => 501.
    void set_worktree_adder(std::function<std::string(const std::string&)> a) {
        worktree_adder_ = std::move(a);
    }

    /// Asked on the build thread before the first build for the index of
    /// another worktree to start from (MasterIndex::index_directory). It may
    /// wait for one. Set before start().
    void set_sibling_index(std::function<std::shared_ptr<MasterIndex>()> s) {
        sibling_index_ = std::move(s);
    }

    /// Gives up the memory of the commits that were asked for.
    void forget_commits();
    CommitIndexes& commits() { return *commits_; }

    /// When a request other than /ping last came in.
    std::chrono::steady_clock::time_point last_activity() const {
        return std::chrono::steady_clock::time_point(
            std::chrono::nanoseconds(
                last_activity_ns_.load(std::memory_order_acquire)));
    }

    /// Installs a callback invoked when the server decides to stop itself
    /// (idle timeout, project root deleted, RSS self-cap). Runs on the
    /// reaper thread AFTER the listener has been stopped and the shutdown
    /// flag raised. An owner whose main loop cannot observe is_running()
    /// (the stdio MCP transport blocks in getline) uses this to exit the
    /// process; without it a self-stop only silences the listener while the
    /// process keeps its full index resident. Set before start().
    void set_self_stop_callback(std::function<void(const char*)> cb);

    /// The index this server serves (owned or externally managed). Stable
    /// for the server's lifetime; used by run_server to build the MCP
    /// runtime over the same index it indexes.
    MasterIndex& index() { return *indexer_; }

    /// True once the index is built and the search engine is published
    /// (the same condition /status reports as ready).
    bool is_ready() const {
        return serving() && !indexing_active_.load(std::memory_order_acquire);
    }

    /// Why the last index build failed, with no index to serve instead.
    /// Empty while a build runs and once one has succeeded. /status reports
    /// it as `error`, and the query endpoints answer 503 with it.
    std::string index_error() const;

    /// Reports the failed build of an externally-managed index, whose owner
    /// builds it (set_search_engine reports the successful one).
    void set_index_error(std::string reason);

    /// The same for the first build of an in-process owner, which runs on the
    /// owner's thread: ignored once a /reindex has taken that build's place,
    /// whose own outcome counts.
    void report_first_build_failure(std::string reason);

    /// False, with the reason, when a failed build left the index a mix of two
    /// generations. For readers that go to it without the engine (MCP).
    bool index_is_whole(std::string& error) const;

    /// Starts listening on the Unix socket. Returns false on failure.
    bool start();

    /// Blocks until the shutdown signal is received.
    void wait();

    /// Gracefully shuts down and joins all owned threads.
    /// Returns true if shutdown completed cleanly.
    bool shutdown();

    /// Returns true if the server is currently running.
    bool is_running() const;

    /// Returns true while the watch path follows the project root.
    bool is_watching() const;

    /// The watch path's backlog; empty while it does not run.
    std::optional<WatchStatus> watch_status() const;

  private:
    void register_handlers();

    // -- Endpoint handlers ----------------------------------------------------
    void handle_ping(const httplib::Request& req, httplib::Response& res);
    void handle_status(const httplib::Request& req, httplib::Response& res);
    void handle_search(const httplib::Request& req, httplib::Response& res);
    void handle_symbol(const httplib::Request& req, httplib::Response& res);
    void handle_fileinfo(const httplib::Request& req, httplib::Response& res);
    void handle_shutdown(const httplib::Request& req, httplib::Response& res);
    void handle_reindex(const httplib::Request& req, httplib::Response& res);
    void handle_stats(const httplib::Request& req, httplib::Response& res);
    void handle_validate(const httplib::Request& req, httplib::Response& res);
    void handle_definition(const httplib::Request& req, httplib::Response& res);
    void handle_references(const httplib::Request& req, httplib::Response& res);
    void handle_callers(const httplib::Request& req, httplib::Response& res);
    void handle_tree(const httplib::Request& req, httplib::Response& res);
    void handle_git_analyze(const httplib::Request& req, httplib::Response& res);
    // Integration routes (server_endpoints_insight.cpp, shapes in
    // docs/INTEGRATION.md).
    void handle_summary(const httplib::Request& req, httplib::Response& res);
    void handle_modules(const httplib::Request& req, httplib::Response& res);
    using Handler = void (IndexServer::*)(const httplib::Request&,
                                          httplib::Response&);
    /// Runs a handler that reads several stores of the index so that all it
    /// says is of one generation (MasterIndex::read_one_generation).
    void answer_of_one_generation(Handler handler, const httplib::Request& req,
                                  httplib::Response& res);
    void handle_list_symbols(const httplib::Request& req,
                             httplib::Response& res);
    void handle_inspect_symbol(const httplib::Request& req,
                               httplib::Response& res);
    void handle_browse_file(const httplib::Request& req,
                            httplib::Response& res);
    void handle_show(const httplib::Request& req, httplib::Response& res);
    void handle_dict(const httplib::Request& req, httplib::Response& res);
    void handle_changed(const httplib::Request& req, httplib::Response& res);

    // -- Helpers --------------------------------------------------------------
    void json_response(httplib::Response& res, const nlohmann::json& body);
    void error_response(httplib::Response& res, int status,
                        const std::string& message);
    bool require_ready(httplib::Response& res);
    /// The commit that the request's `at` names, or null for the files as they
    /// are. False when it is wrong; the response then says so.
    bool commit_asked_for(const nlohmann::json& body, std::string& at,
                          std::shared_ptr<CommitIndex>& commit,
                          httplib::Response& res);

    std::string language_from_path(const std::string& path) const;

    Config config_;
    std::unique_ptr<MasterIndex> owned_indexer_;
    MasterIndex* indexer_{};
    std::unique_ptr<CommitIndexes> commits_;
    // The published search engine, and the readiness flag. It is an RCU
    // slot: a handler that uses the engine loads a shared_ptr and holds it
    // for the whole call, so a reindex that publishes a new engine frees the
    // old one only when the last search holding it returns. It held a raw
    // pointer into a unique_ptr the reindex thread replaced, and a search
    // running across the swap used freed memory (SIGSEGV, models/README.md
    // F3). An engine installed by set_search_engine is the caller's and is
    // held without ownership.
    AtomicSharedPtr<SearchEngine> search_engine_;

    bool engine_published() const {
        return search_engine_.load(std::memory_order_acquire) != nullptr;
    }
    void publish_engine(std::shared_ptr<SearchEngine> engine);

    /// An engine is there and what it reads is one generation. An engine alone
    /// is not enough: a build that breaks off publishes what it has written
    /// before its thread can withdraw the engine.
    bool serving() const;

    /// Runs a build of indexer_. False when it failed, with `error` saying why.
    /// An exception is such a failure: the build runs on its own thread, where
    /// one that escaped would end the process.
    bool run_build(const std::function<bool()>& build, std::string& error);
    mutable std::mutex index_error_mu_;
    std::string index_error_;  // Guarded by index_error_mu_.
    std::atomic<int64_t> index_failed_at_ns_{0};  // 0 = no failed build.

    httplib::Server svr_;
    std::string socket_path_;
    std::string build_id_override_;

    std::chrono::steady_clock::time_point start_time_;
    std::atomic<bool> running_{false};
    // httplib::Server::stop() is NOT idempotent under a debug build: of two
    // racing calls (reaper self-stop vs owner shutdown) the second finds
    // svr_sock_ already INVALID while is_running_ is still true and trips
    // httplib's assert. stop_listener_once() gates the real stop on this
    // flag; start() re-arms it for the next listen.
    std::atomic<bool> listener_stop_issued_{false};
    // Set by the listen thread when bind/setup has conclusively failed
    // (thread is about to return). start()'s readiness wait blocks on
    // svr_.is_running() OR this flag instead of a fixed 500ms poll, so a
    // failed start joins an already-finished listener instead of racing
    // a slow one, and a slow-but-successful bind is never given up on.
    std::atomic<bool> listener_bind_failed_{false};
    std::atomic<bool> indexing_active_{false};
    // Write-side only: serialises engine publication between the indexing
    // thread and set_search_engine. Readers never take it.
    mutable std::shared_mutex mu_;
    std::mutex lifecycle_mu_;
    bool handlers_registered_{false};

    std::mutex shutdown_mu_;
    std::condition_variable shutdown_cv_;
    bool shutdown_requested_{false};

    // The /shutdown endpoint defers the actual shutdown by ~100ms (so the HTTP
    // response flushes first). That delay runs on this thread, owned by the
    // server and joined before teardown so it can never outlive the object and
    // touch freed members (shutdown_mu_/shutdown_requested_/shutdown_cv_).
    // `shutdown_triggered_` guards single-spawn across concurrent /shutdown
    // requests. (Previously a detached thread — a use-after-free under fast
    // teardown, TSan-confirmed: see efsw-server-concurrency-races.)
    std::atomic<bool> shutdown_triggered_{false};
    std::thread shutdown_trigger_;

    std::thread listen_thread_;

    // Inode of the Unix socket this server bound (0 = none/unknown).
    // Teardown unlinks the socket path only while it still holds this
    // inode, so a successor server that rebound the same path during a
    // restart race is never orphaned by our unlink.
    std::atomic<uint64_t> bound_socket_ino_{0};

    // flock fd claiming the socket path for this server's lifetime (-1 =
    // unclaimed / Windows). Taken before probe+bind in start(), given back by
    // release_address(); the kernel releases it on process death.
    int socket_lock_fd_{-1};
    bool keeps_address_{false};  // see keep_address_after_shutdown

    // -- Lifecycle reaper -----------------------------------------------------
    // One background thread per server enforcing three policies:
    //   1. idle exit: no non-/ping request for server.idle_timeout_sec;
    //   2. root-gone exit: the project root existed at start() and has since
    //      been deleted (the leak class: index a temp dir, delete it, server
    //      lives forever);
    //   3. instance eviction (registry enabled only): on startup, dead peer
    //      registry entries are reaped and least-recently-active live peers
    //      beyond server.max_instances are asked to /shutdown.
    // The reaper never calls shutdown_locked() (it is joined there); it exits
    // the process's serve loop by clearing running_ and signalling
    // shutdown_cv_, and the owner completes teardown via shutdown().
    std::thread reaper_thread_;
    std::atomic<int64_t> last_activity_ns_{0};
    std::chrono::milliseconds reaper_tick_{500};
    std::optional<std::chrono::milliseconds> idle_timeout_for_test_;
    std::atomic<int64_t> last_registry_touch_ns_{0};
    std::string registry_dir_;   // empty = registry/eviction disabled
    std::string registry_path_;  // this server's registry file, once published
    // Tells the servers of one process apart in the registry.
    const uint64_t serial_ = [] {
        static std::atomic<uint64_t> last{0};
        return ++last;
    }();

    // POST /mcp dispatcher (see set_mcp_dispatcher). Set before start().
    std::function<std::string(const std::string&)> mcp_dispatcher_;

    std::shared_ptr<const std::atomic<int>> others_running_;  // see share_process
    bool few_idle_workers_{false};
    std::function<std::string(const std::string&)> worktree_adder_;
    std::function<std::shared_ptr<MasterIndex>()> sibling_index_;
    // Set once teardown has finished; the watchdog of a forced /shutdown can
    // outlive this server.
    std::shared_ptr<std::atomic<bool>> torn_down_ =
        std::make_shared<std::atomic<bool>>(false);

    // Self-stop notification (see set_self_stop_callback). Set before
    // start(); invoked from request_self_stop with the stop reason.
    std::function<void(const char*)> self_stop_cb_;

    // request_self_stop is reachable from three threads (reaper policies,
    // the /shutdown trigger, owner teardown paths), and the callback it
    // fires typically exits the process — firing it twice would double-
    // report and double-exit. CAS gate: first caller wins, the rest are
    // redundant by construction. start() re-arms it for the next listen.
    std::atomic<bool> self_stop_notified_{false};

    void reaper_loop();
    void touch_activity();
    void publish_registry_entry();
    bool write_registry_file();
    void evict_excess_peers();
    void request_self_stop(const char* reason);

    // Background indexing thread. Owns the in-flight indexing run
    // (initial start-up index or any /reindex request). Tracked by the
    // server so shutdown can request cooperative cancellation and join
    // before destruction. `indexing_thread_mu_` serialises the
    // cancel/swap/join sequence across concurrent reindex requests and
    // the shutdown path; without serialising the assignment with the
    // cancel, two callers could race and overwrite a joinable thread,
    // which terminates the process.
    std::thread indexing_thread_;
    std::mutex indexing_thread_mu_;
    // The thread's body has not returned: it alone says when its build is over.
    // Under build_end_mu_, like the next one.
    bool own_build_running_ = false;
    // The owner published an engine while the build ran: its end makes the
    // engine count (models/races/late-engine-race.kdl).
    bool engine_waits_for_build_ = false;
    // Taken last and held for a few stores only: the build's thread takes it
    // while indexing_thread_mu_ may be held to join that thread.
    std::mutex build_end_mu_;

    // Cancels and joins any background indexing thread. Safe to call
    // multiple times. Called from shutdown().
    void cancel_indexing_thread();
    bool shutdown_locked();
    void stop_listener_once();

    // -- Watch path -----------------------------------------------------------
    // Per-server watch pipeline, stopped (destroyed, joining the efsw worker
    // and debounce timer) on shutdown. Lifecycle-only: never touched from a
    // request path.
    // Concurrency: set_search_engine() starts it from the thread that built
    // the index, which in `lci mcp` is a warmup thread that can finish while
    // the transport thread runs shutdown(). `watch_mu_` guards the pointer,
    // and `watch_closed_` keeps a start that arrives after shutdown() from
    // leaving a watcher behind; the next start() opens it again
    // (models/tla/WatchShutdown.tla).
    void start_watch_pipeline();
    void stop_watch_pipeline();
    mutable std::mutex watch_mu_;
    std::unique_ptr<WatchPipeline> watch_pipeline_;
    bool watch_closed_ = false;

    // Cancels any in-flight indexing run, joins its thread, and
    // installs `new_thread` as the active indexing thread. Atomic with
    // respect to other callers; the prior thread is joined under the
    // same lock that gates the swap so concurrent callers serialise
    // through this function rather than racing on `indexing_thread_`.
    void swap_indexing_thread(std::function<void()> body);
};

}  // namespace lci
