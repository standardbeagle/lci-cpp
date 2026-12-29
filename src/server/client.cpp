#include <lci/server/client.h>
#include <lci/core/poll.h>
#include <lci/core/portable.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <optional>

#include <httplib.h>

namespace lci {

#ifdef _WIN32
namespace {
// Windows transport is loopback TCP "host:<numeric port>". Constructing an
// httplib::Client from any other spelling — a malformed port, or a stale
// unix-socket PATH read out of a dead registry entry — crashes inside
// httplib's URL parsing (observed as SEH 0xc0000005 on the CI leg).
// Validate the shape and fail fast as "not reachable" instead.
bool valid_tcp_address(const std::string& addr) {
    auto colon = addr.rfind(':');
    if (colon == std::string::npos || colon + 1 >= addr.size()) return false;
    if (addr.find('/') != std::string::npos ||
        addr.find('\\') != std::string::npos) {
        return false;
    }
    for (size_t i = colon + 1; i < addr.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(addr[i]))) return false;
    }
    return true;
}
}  // namespace
#endif

namespace {
// The one place that opens a connection to the server at `address`: a Unix
// socket, on Windows "127.0.0.1:<port>". Empty, with `error` set, when the
// address cannot be one.
std::optional<httplib::Client> open_connection(
    const std::string& address, std::chrono::milliseconds connect_timeout,
    std::chrono::milliseconds read_timeout, std::string& error) {
#ifdef _WIN32
    if (!valid_tcp_address(address)) {
        error = "failed to connect to server at " + address +
                ": invalid address";
        return std::nullopt;
    }
    httplib::Client cli("http://" + address);
#else
    (void)error;
    httplib::Client cli(address);
    cli.set_address_family(AF_UNIX);
#endif
#ifdef SO_NOSIGPIPE
    // macOS has no send flag for this (Linux: CPPHTTPLIB_SEND_FLAGS in
    // CMakeLists.txt). A server that closes during a send is a failed request,
    // not a SIGPIPE that ends this process. Only this socket: `lci search |
    // head` relies on the signal.
    cli.set_socket_options([](socket_t sock) {
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_NOSIGPIPE, 1);
    });
#endif
    cli.set_connection_timeout(connect_timeout);
    cli.set_read_timeout(read_timeout);
    // Local IPC: never negotiate compression. httplib advertises "br, gzip"
    // by default (this build links brotli+zlib), and the server then
    // brotli-encodes large responses at max quality — measured 1.86s vs
    // 0.11s uncompressed for a 176 KB /search page over the unix socket.
    // Compression buys nothing on a local socket; identity keeps the
    // round-trip at transfer cost.
    cli.set_default_headers({{"Accept-Encoding", "identity"}});
    return cli;
}
}  // namespace

Client::Client() : socket_path_(get_socket_path()) {
    portable::prime_ctype_narrow_cache();
}

Client::Client(const std::string& socket_path) : socket_path_(socket_path) {
    portable::prime_ctype_narrow_cache();
}

bool Client::is_server_running() {
    std::string err;
    auto resp = ping(err);
    return resp.has_value();
}

std::optional<PingResponse> Client::ping(std::string& error) {
    auto j = post_json("/ping", nlohmann::json{}, error);
    if (!j) return std::nullopt;

    PingResponse resp;
    resp.uptime_seconds = j->value("uptime_seconds", 0.0);
    resp.version = j->value("version", "");
    resp.build_id_value = j->value("build_id", "");
    resp.root = j->value("root", "");
    resp.api_version = j->value("api_version", 0);
    return resp;
}

std::optional<IndexStatus> Client::get_status(std::string& error) {
    auto j = get_json("/status", error);
    if (!j) return std::nullopt;

    IndexStatus status;
    status.ready = j->value("ready", false);
    status.file_count = j->value("file_count", 0);
    status.symbol_count = j->value("symbol_count", 0);
    status.indexing_active = j->value("indexing_active", false);
    status.progress = j->value("progress", 0.0);
    if (auto it = j->find("indexing_progress");
        it != j->end() && it->is_object()) {
        status.files_scanned = it->value("files_scanned", 0);
        status.percent_complete = it->value("percent_complete", 0);
        status.phase = it->value("phase", "");
    }
    status.error = j->value("error", "");
    return status;
}

std::optional<nlohmann::json> Client::search(
    const std::string& pattern, int max_results, bool case_insensitive,
    bool declaration_only, std::string& error,
    const std::vector<std::string>& paths, const std::string& at) {
    nlohmann::json body = {
        {"pattern", pattern},
        {"max_results", max_results},
        {"case_insensitive", case_insensitive},
        {"declaration_only", declaration_only}};
    // Only attach `paths` when scoping is requested so unscoped queries keep
    // their exact prior wire shape.
    if (!paths.empty()) body["paths"] = paths;
    auto j = post_at("/search", std::move(body), at, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "search error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }
    return j;
}

std::optional<nlohmann::json> Client::get_symbol(uint64_t symbol_id,
                                                 std::string& error) {
    nlohmann::json body = {{"symbol_id", symbol_id}};
    auto j = post_json("/symbol", body, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "symbol error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }
    return j;
}

std::optional<nlohmann::json> Client::get_file_info(uint32_t file_id,
                                                    std::string& error) {
    nlohmann::json body = {{"file_id", file_id}};
    auto j = post_json("/fileinfo", body, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "file info error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }
    return j;
}

bool Client::shutdown(bool force, std::string& error) {
    nlohmann::json body = {{"force", force}};
    auto j = post_json("/shutdown", body, error);
    if (!j) return false;

    if (!j->value("success", false)) {
        error = "shutdown failed: " + j->value("message", "unknown");
        return false;
    }
    return true;
}

bool Client::add_worktree(const nlohmann::json& request, std::string& error) {
    return post_json("/worktree", request, error).has_value();
}

bool Client::reindex(const std::string& path, std::string& error) {
    nlohmann::json body = {{"path", path}};
    auto j = post_json("/reindex", body, error);
    if (!j) return false;

    if (!j->value("success", false)) {
        error = "reindex failed: " + j->value("message", "unknown");
        return false;
    }
    return true;
}

std::optional<DefinitionList> Client::get_definition(
    const std::string& pattern, int max_results, std::string& error) {
    nlohmann::json body = {{"pattern", pattern}, {"max_results", max_results}};
    auto j = post_json("/definition", body, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "definition error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }

    DefinitionList out;
    out.total = j->value("total", 0);
    if (j->contains("definitions") && (*j)["definitions"].is_array()) {
        for (const auto& d : (*j)["definitions"]) {
            DefinitionLocation loc;
            loc.name = d.value("name", "");
            loc.type = d.value("type", "");
            loc.file_path = d.value("file_path", "");
            loc.line = d.value("line", 0);
            loc.column = d.value("column", 0);
            loc.signature = d.value("signature", "");
            loc.declaration = d.value("declaration", false);
            loc.doc_comment = d.value("doc_comment", "");
            out.definitions.push_back(std::move(loc));
        }
    }
    return out;
}

std::optional<nlohmann::json> Client::get_callers(const std::string& symbol,
                                                  int max_callers,
                                                  std::string& error) {
    nlohmann::json body = {{"pattern", symbol},
                           {"max_callers", max_callers}};
    auto j = post_json("/callers", body, error);
    if (!j) return std::nullopt;
    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "callers error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }
    return j;
}

std::optional<std::vector<ReferenceLocation>> Client::get_references(
    const std::string& pattern, int max_results, std::string& error) {
    nlohmann::json body = {{"pattern", pattern}, {"max_results", max_results}};
    auto j = post_json("/references", body, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "references error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }

    std::vector<ReferenceLocation> refs;
    if (j->contains("references") && (*j)["references"].is_array()) {
        for (const auto& r : (*j)["references"]) {
            ReferenceLocation loc;
            loc.file_path = r.value("file_path", "");
            loc.line = r.value("line", 0);
            loc.column = r.value("column", 0);
            loc.context = r.value("context", "");
            loc.match_text = r.value("match_text", "");
            refs.push_back(std::move(loc));
        }
    }
    return refs;
}

std::optional<nlohmann::json> Client::get_tree(const TreeRequest& req,
                                               std::string& error) {
    nlohmann::json body = {{"function_name", req.function_name},
                           {"max_depth", req.max_depth},
                           {"show_lines", req.show_lines},
                           {"compact", req.compact},
                           {"exclude", req.exclude},
                           {"agent_mode", req.agent_mode}};
    auto j = post_json("/tree", body, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "tree error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }
    return j;
}

std::optional<StatsResponse> Client::get_stats(std::string& error) {
    auto j = post_json("/stats", nlohmann::json{}, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "stats error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }

    StatsResponse stats;
    stats.file_count = j->value("file_count", 0);
    stats.symbol_count = j->value("symbol_count", 0);
    stats.index_size_bytes = j->value("index_size_bytes", int64_t{0});
    stats.build_duration_ms = j->value("build_duration_ms", int64_t{0});
    stats.memory_rss_mb = j->value("memory_rss_mb", 0.0);
    // -1 sentinel: the server omits num_threads on platforms with no cheap
    // live thread count. Distinct from a genuine 0.
    stats.num_threads = j->value("num_threads", -1);
    stats.uptime_seconds = j->value("uptime_seconds", 0.0);
    stats.search_count = j->value("search_count", int64_t{0});
    stats.avg_search_time_ms = j->value("avg_search_time_ms", 0.0);
    return stats;
}

std::optional<nlohmann::json> Client::validate(std::string& error) {
    return post_json("/validate", nlohmann::json::object(), error);
}

bool Client::wait_for_ready(std::chrono::milliseconds timeout,
                            std::string& error) {
    // `timeout` bounds STALL, not total wall clock: a large corpus
    // legitimately indexes for longer than any fixed guess (next.js blew a
    // 120 s cap and the caller abandoned a healthy server mid-index). As
    // long as the server keeps reporting forward progress, keep waiting;
    // fail only when progress stops for a full timeout window. A server
    // that never answers status makes no progress and still times out.
    auto last_advance = std::chrono::steady_clock::now();
    double last_progress = -1.0;
    int last_files = -1;
    int last_scanned = -1;
    int last_percent = -1;

    bool ready = false;
    bool failed = false;
    // Over when the index is ready or has failed, or has stalled.
    const auto over = [&] {
        std::string err;
        auto status = get_status(err);
        if (status) {
            if (status->ready) return ready = true;
            if (!status->error.empty()) {
                // The build is over and there is no index: waiting for
                // progress would only turn the reason into "stalled".
                error = status->error;
                return failed = true;
            }
            // file_count/progress only move once the index is ready; the
            // in-flight signal is files_scanned/percent_complete from the
            // indexing_progress block. Key stall detection on all of them.
            if (status->progress > last_progress ||
                status->file_count > last_files ||
                status->files_scanned > last_scanned ||
                status->percent_complete > last_percent) {
                last_progress = std::max(last_progress, status->progress);
                last_files = std::max(last_files, status->file_count);
                last_scanned = std::max(last_scanned, status->files_scanned);
                last_percent =
                    std::max(last_percent, status->percent_complete);
                last_advance = std::chrono::steady_clock::now();
            }
        }
        return std::chrono::steady_clock::now() - last_advance > timeout;
    };
    // No wall-clock limit: `over` ends the wait on a stall.
    poll_until(over, std::chrono::hours{24 * 365},
               std::chrono::milliseconds{100});
    if (ready) return true;
    if (failed) return false;

    if (last_files >= 0) {
        error = "index stalled: no progress for " +
                std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                                   timeout)
                                   .count()) +
                "s (last: " + std::to_string(last_files) + " files, " +
                std::to_string(last_scanned) + " scanned, " +
                std::to_string(last_progress) + " progress)";
    } else {
        error = "timeout waiting for index to be ready";
    }
    return false;
}

std::optional<nlohmann::json> Client::git_analyze(
    const GitAnalyzeRequest& req, std::string& error) {
    nlohmann::json body = {{"scope", req.scope}};
    if (!req.base_ref.empty()) body["base_ref"] = req.base_ref;
    if (!req.target_ref.empty()) body["target_ref"] = req.target_ref;
    if (!req.focus.empty()) body["focus"] = req.focus;
    if (req.similarity_threshold) {
        body["similarity_threshold"] = *req.similarity_threshold;
    }
    if (req.max_findings > 0) body["max_findings"] = req.max_findings;

    auto j = post_json("/git-analyze", body, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "git analyze error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }
    return j;
}

std::optional<nlohmann::json> Client::list_symbols(
    const ListSymbolsRequest& req, std::string& error) {
    nlohmann::json body = {{"kind", req.kind}};
    if (!req.file.empty()) body["file"] = req.file;
    if (!req.file_glob.empty()) body["file_glob"] = req.file_glob;
    if (req.exported.has_value()) body["exported"] = *req.exported;
    if (!req.name.empty()) body["name"] = req.name;
    if (!req.receiver.empty()) body["receiver"] = req.receiver;
    if (req.min_complexity.has_value()) {
        body["min_complexity"] = *req.min_complexity;
    }
    if (req.max_complexity.has_value()) {
        body["max_complexity"] = *req.max_complexity;
    }
    if (req.min_params.has_value()) body["min_params"] = *req.min_params;
    if (req.max_params.has_value()) body["max_params"] = *req.max_params;
    if (!req.flags.empty()) body["flags"] = req.flags;
    if (!req.sort.empty()) body["sort"] = req.sort;
    if (req.max > 0) body["max"] = req.max;
    if (req.offset > 0) body["offset"] = req.offset;
    if (!req.include.empty()) body["include"] = req.include;
    if (!req.levels.empty()) body["levels"] = req.levels;

    auto j = post_json("/list-symbols", body, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "list symbols error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }
    return j;
}

std::optional<nlohmann::json> Client::inspect_symbol(
    const InspectSymbolRequest& req, std::string& error) {
    nlohmann::json body;
    if (!req.name.empty()) body["name"] = req.name;
    if (!req.id.empty()) body["id"] = req.id;
    if (!req.file.empty()) body["file"] = req.file;
    if (!req.type.empty()) body["type"] = req.type;
    if (!req.include.empty()) body["include"] = req.include;
    if (!req.levels.empty()) body["levels"] = req.levels;
    if (req.rows) body["rows"] = true;
    if (req.max_depth > 0) body["max_depth"] = req.max_depth;

    auto j = post_json("/inspect-symbol", body, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "inspect symbol error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }
    return j;
}

std::optional<nlohmann::json> Client::browse_file(
    const BrowseFileRequest& req, std::string& error) {
    nlohmann::json body;
    if (!req.file.empty()) body["file"] = req.file;
    if (req.file_id.has_value()) body["file_id"] = *req.file_id;
    if (!req.kind.empty()) body["kind"] = req.kind;
    if (req.exported.has_value()) body["exported"] = *req.exported;
    if (!req.sort.empty()) body["sort"] = req.sort;
    if (req.max > 0) body["max"] = req.max;
    if (!req.include.empty()) body["include"] = req.include;
    if (!req.levels.empty()) body["levels"] = req.levels;
    if (req.locals) body["locals"] = true;
    if (req.show_imports) body["show_imports"] = true;
    if (req.show_stats) body["show_stats"] = true;
    if (!req.if_content_hash.empty()) {
        body["if_content_hash"] = req.if_content_hash;
    }

    auto j = post_at("/browse-file", std::move(body), req.at, error);
    if (!j) return std::nullopt;

    if (j->contains("error") && !(*j)["error"].get<std::string>().empty()) {
        error = "browse file error: " + (*j)["error"].get<std::string>();
        return std::nullopt;
    }
    return j;
}

std::optional<nlohmann::json> Client::dict(
    const std::string& question, int max_elements, const std::string& levels,
    const std::vector<std::string>& paths, const std::string& at,
    std::string& error) {
    nlohmann::json body{{"question", question}, {"max_elements", max_elements}};
    if (!levels.empty()) body["levels"] = levels;
    if (!paths.empty()) body["paths"] = paths;
    return post_at("/dict", std::move(body), at, error);
}

std::optional<nlohmann::json> Client::name_check(
    const std::string& name, const std::string& kind, const std::string& file,
    int max_elements, const std::string& levels, std::string& error) {
    nlohmann::json body{{"name", name},
                        {"kind", kind},
                        {"file", file},
                        {"max_elements", max_elements}};
    if (!levels.empty()) body["levels"] = levels;
    return post_json("/dict", body, error);
}

std::optional<nlohmann::json> Client::show(
    const std::vector<std::string>& targets, int max_lines,
    const std::string& at, std::string& error, const std::string& levels) {
    nlohmann::json body{{"targets", targets}, {"max_lines", max_lines}};
    if (!levels.empty()) body["levels"] = levels;
    return post_at("/show", std::move(body), at, error);
}

std::optional<nlohmann::json> Client::changed(const std::string& range,
                                              std::string& error) {
    return post_json("/changed", {{"range", range}}, error);
}

void Client::set_timeout(std::chrono::milliseconds timeout) {
    timeout_ = timeout;
}

int Client::mcp_dispatch(const std::string& line, std::string& response_out,
                         std::string& error) {
    // A tool call blocks server-side until the index + MCP runtime are
    // warm; the read timeout must cover a full first index, not one IPC
    // round-trip.
    auto cli = open_connection(socket_path_, timeout_,
                               std::chrono::minutes{15}, error);
    if (!cli) return kMcpUnreachable;

    auto res = cli->Post("/mcp", line, "application/json");
    if (!res) {
        const bool unreachable =
            res.error() == httplib::Error::Connection ||
            res.error() == httplib::Error::ConnectionTimeout;
        error = (unreachable ? "failed to connect to server at "
                             : "lost the connection to the server at ") +
                socket_path_ + ": " + httplib::to_string(res.error());
        return unreachable ? kMcpUnreachable : kMcpLost;
    }
    response_out = res->body;
    return res->status;
}

std::optional<nlohmann::json> Client::post_at(const std::string& path,
                                              nlohmann::json body,
                                              const std::string& at,
                                              std::string& error) {
    if (!at.empty()) body["at"] = at;
    auto j = post_json(path, body, error);
    if (!j || at.empty() || j->contains("commit") || j->contains("error")) {
        return j;
    }
    // A server that does not know `at` has read the files on the disk.
    error = "the running server is of an older build and cannot read " + at +
            "; run `lci shutdown` and ask again";
    return std::nullopt;
}

std::optional<nlohmann::json> Client::post_json(const std::string& path,
                                                const nlohmann::json& body,
                                                std::string& error) {
    auto cli = open_connection(socket_path_, timeout_, timeout_, error);
    if (!cli) return std::nullopt;

    auto res = cli->Post(path, body.dump(), "application/json");
    if (!res) {
        error = "failed to connect to server at " + socket_path_ + ": " +
                httplib::to_string(res.error());
        return std::nullopt;
    }

    if (res->status != 200) {
        error = "server error (HTTP " + std::to_string(res->status) +
                "): " + res->body;
        return std::nullopt;
    }

    try {
        return nlohmann::json::parse(res->body);
    } catch (const nlohmann::json::parse_error& e) {
        error = std::string("failed to decode response: ") + e.what();
        return std::nullopt;
    }
}

std::optional<nlohmann::json> Client::get_json(const std::string& path,
                                               std::string& error) {
    auto cli = open_connection(socket_path_, timeout_, timeout_, error);
    if (!cli) return std::nullopt;

    auto res = cli->Get(path);
    if (!res) {
        error = "failed to connect to server at " + socket_path_ + ": " +
                httplib::to_string(res.error());
        return std::nullopt;
    }

    if (res->status != 200) {
        error = "server error (HTTP " + std::to_string(res->status) +
                "): " + res->body;
        return std::nullopt;
    }

    try {
        return nlohmann::json::parse(res->body);
    } catch (const nlohmann::json::parse_error& e) {
        error = std::string("failed to decode response: ") + e.what();
        return std::nullopt;
    }
}

}  // namespace lci
