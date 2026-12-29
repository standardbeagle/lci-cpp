#pragma once

#include <chrono>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <lci/server/server.h>

namespace lci {

/// HTTP client for communicating with an IndexServer over a Unix domain socket.
///
/// Each method maps 1:1 to a server endpoint. Connection errors and HTTP errors
/// are reported via the returned string (empty on success for void-like calls)
/// or via exceptions for JSON parse failures.
///
/// Thread safety: Not thread-safe. Each thread should use its own Client.
class Client {
  public:
    /// Creates a client using the default socket path.
    Client();

    /// Creates a client with a specific socket path.
    explicit Client(const std::string& socket_path);

    /// The address this client talks to: an AF_UNIX socket path, or
    /// "127.0.0.1:<port>" on Windows.
    const std::string& address() const { return socket_path_; }

    /// Returns true if the server responds to a ping.
    bool is_server_running();

    /// Sends a health check. Returns nullopt on connection failure.
    std::optional<PingResponse> ping(std::string& error);

    /// Retrieves the current index status.
    std::optional<IndexStatus> get_status(std::string& error);

    /// Performs a search query. `paths` scopes results to those files or
    /// directory prefixes (ripgrep `rg pattern [path...]` convention); empty
    /// leaves the search unscoped.
    std::optional<nlohmann::json> search(const std::string& pattern,
                                         int max_results,
                                         bool case_insensitive,
                                         bool declaration_only,
                                         std::string& error,
                                         const std::vector<std::string>& paths =
                                             {},
                                         const std::string& at = {});

    /// Retrieves symbol information by ID.
    std::optional<nlohmann::json> get_symbol(uint64_t symbol_id,
                                             std::string& error);

    /// Retrieves file information by ID.
    std::optional<nlohmann::json> get_file_info(uint32_t file_id,
                                                std::string& error);

    /// Requests server shutdown.
    bool shutdown(bool force, std::string& error);

    /// Asks the server's process to serve another worktree too: `request` has
    /// its root and the flags its index is built with.
    bool add_worktree(const nlohmann::json& request, std::string& error);

    /// Triggers a re-index.
    bool reindex(const std::string& path, std::string& error);

    /// Searches for symbol definitions by name pattern.
    std::optional<DefinitionList> get_definition(
        const std::string& pattern, int max_results, std::string& error);

    /// Searches for symbol references by name pattern.
    std::optional<std::vector<ReferenceLocation>> get_references(
        const std::string& pattern, int max_results, std::string& error);

    /// Resolved callers-of report for a symbol (see build_callers_report
    /// for the JSON shape). `max_callers` caps the confirmed caller groups.
    std::optional<nlohmann::json> get_callers(const std::string& symbol,
                                              int max_callers,
                                              std::string& error);

    /// Generates a function call hierarchy tree.
    std::optional<nlohmann::json> get_tree(const TreeRequest& req,
                                           std::string& error);

    /// Retrieves index statistics.
    std::optional<StatsResponse> get_stats(std::string& error);
    /// The answer of /validate: checks, violation_count, violation_samples.
    std::optional<nlohmann::json> validate(std::string& error);

    /// Waits until the index is ready. `timeout` bounds STALL, not total
    /// wall clock: while the server reports forward progress (progress or
    /// file_count advancing), the wait continues — big corpora index for
    /// longer than any fixed guess. Fails once no progress is observed for
    /// a full timeout window (which also covers an unreachable server).
    bool wait_for_ready(std::chrono::milliseconds timeout,
                        std::string& error);

    /// Performs git change analysis.
    std::optional<nlohmann::json> git_analyze(const GitAnalyzeRequest& req,
                                              std::string& error);

    /// Lists symbols matching filters.
    std::optional<nlohmann::json> list_symbols(const ListSymbolsRequest& req,
                                               std::string& error);

    /// Deep-inspects a symbol.
    std::optional<nlohmann::json> inspect_symbol(
        const InspectSymbolRequest& req, std::string& error);

    /// Lists all symbols in a file.
    std::optional<nlohmann::json> browse_file(const BrowseFileRequest& req,
                                              std::string& error);

    /// A name against the project's words; `kind` and `file` may be empty.
    std::optional<nlohmann::json> name_check(const std::string& name,
                                             const std::string& kind,
                                             const std::string& file,
                                             int max_elements,
                                             const std::string& levels,
                                             std::string& error);

    /// What the project calls something, and the elements meant by it; see
    /// dictionary_answer.
    std::optional<nlohmann::json> dict(const std::string& question,
                                       int max_elements,
                                       const std::string& levels,
                                       const std::vector<std::string>& paths,
                                       const std::string& at,
                                       std::string& error);

    /// The code behind each target; see show_source. With `levels` these of
    /// each element instead; see levels_of.
    std::optional<nlohmann::json> show(const std::vector<std::string>& targets,
                                       int max_lines, const std::string& at,
                                       std::string& error,
                                       const std::string& levels = {});

    /// The functions that changed between two commits, `base..head` as git
    /// writes it, or since `base`.
    std::optional<nlohmann::json> changed(const std::string& range,
                                          std::string& error);

    /// mcp_dispatch result: no server accepted the connection, so the frame
    /// was not delivered.
    static constexpr int kMcpUnreachable = -1;
    /// mcp_dispatch result: the connection was lost after it was made. The
    /// server may have run the frame.
    static constexpr int kMcpLost = -2;

    /// Forwards one raw JSON-RPC frame to the server's POST /mcp bridge
    /// endpoint. Returns the HTTP status, or kMcpUnreachable / kMcpLost on
    /// transport failure, filling `error`; `response_out` receives the wire
    /// response body verbatim (empty on 204/notification). Uses a long read
    /// timeout: the server blocks tool calls until its index and MCP runtime
    /// are warm.
    int mcp_dispatch(const std::string& line, std::string& response_out,
                     std::string& error);

    /// Sets the connection and read timeout.
    void set_timeout(std::chrono::milliseconds timeout);

    /// For requests that read a commit: the first one about it waits until
    /// the server has read its files.
    static constexpr std::chrono::minutes kCommitTimeout{5};

  private:
    /// Posts JSON to the given path and returns the parsed response.
    /// On failure, sets error and returns nullopt.
    std::optional<nlohmann::json> post_json(const std::string& path,
                                            const nlohmann::json& body,
                                            std::string& error);

    /// post_json for a request about the commit `at`; empty is the disk. An
    /// answer that names no commit is an error then: it is that of the disk.
    std::optional<nlohmann::json> post_at(const std::string& path,
                                          nlohmann::json body,
                                          const std::string& at,
                                          std::string& error);

    /// GET request returning parsed JSON.
    std::optional<nlohmann::json> get_json(const std::string& path,
                                           std::string& error);

    std::string socket_path_;
    std::chrono::milliseconds timeout_{30000};
};

}  // namespace lci
