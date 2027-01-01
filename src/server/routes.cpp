#include <lci/server/server.h>

#include <algorithm>
#include <functional>
#include <string>
#include <thread>

#include <lci/language_map.h>

#include "worker_pool.h"

namespace lci {

// -- Handler registration -----------------------------------------------------

void IndexServer::register_handlers() {
    // Listener caps. The server is loopback-only (Unix socket / 127.0.0.1),
    // but a runaway or buggy local client must still not be able to park an
    // unbounded body in memory or pin a worker on a dead connection.
    //   - 16 MiB body: an order of magnitude above the largest legitimate
    //     request (JSON tool calls; /mcp lines) while far below index size.
    //   - 30 s socket read/write timeouts: per-I/O-op stall bounds, not
    //     handler-duration bounds — a slow /reindex still answers, a peer
    //     that stops draining does not hold a worker forever.
    //   - keep-alive capped so one connection cannot monopolise a worker
    //     indefinitely; clients reconnect transparently.
    constexpr size_t kMaxRequestBodyBytes = 16ull * 1024 * 1024;
    constexpr time_t kSocketTimeoutSec = 30;
    constexpr size_t kKeepAliveMaxRequests = 64;
    svr_.set_payload_max_length(kMaxRequestBodyBytes);
    svr_.set_read_timeout(kSocketTimeoutSec, 0);
    svr_.set_write_timeout(kSocketTimeoutSec, 0);
    svr_.set_keep_alive_max_count(kKeepAliveMaxRequests);

    // Bounded worker pool: see kMaxQueuedRequests / kMinServerWorkerThreads
    // in server.h. The /mcp handler parks its worker on the warmup latch for
    // the whole initial index; the default pool (8 workers, unbounded queue)
    // mutes /ping and /shutdown under >=8 concurrent bridge calls.
    svr_.new_task_queue = [few = few_idle_workers_] {
        const size_t workers = std::max<size_t>(
            std::thread::hardware_concurrency(), kMinServerWorkerThreads);
        constexpr size_t kFewWorkers = 2;
        return new WorkerPool(few ? kFewWorkers : workers, workers,
                              kMaxQueuedRequests);
    };

    // /ping is excluded from activity stamping so liveness probes (client
    // discovery, peer eviction scans) don't keep an otherwise-unused server
    // alive forever.
    svr_.set_pre_routing_handler(
        [this](const httplib::Request& req, httplib::Response&) {
            if (req.path != "/ping") {
                touch_activity();
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });

    svr_.Post("/ping",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_ping(r, s);
              });
    svr_.Post("/status",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_status(r, s);
              });
    svr_.Post("/search",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_search(r, s);
              });
    svr_.Post("/symbol",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_symbol(r, s);
              });
    svr_.Post("/fileinfo",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_fileinfo(r, s);
              });
    svr_.Post("/shutdown",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_shutdown(r, s);
              });
    svr_.Post("/reindex",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_reindex(r, s);
              });
    svr_.Post("/stats",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_stats(r, s);
              });
    svr_.Post("/validate",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_validate(r, s);
              });
    svr_.Post("/definition",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_definition(r, s);
              });
    svr_.Post("/references",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_references(r, s);
              });
    svr_.Post("/callers",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_callers(r, s);
              });
    svr_.Post("/tree",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_tree(r, s);
              });
    svr_.Post("/git-analyze",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_git_analyze(r, s);
              });
    svr_.Post("/summary",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_summary(r, s);
              });
    svr_.Post("/modules",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_modules(r, s);
              });
    svr_.Post("/list-symbols",
              [this](const httplib::Request& r, httplib::Response& s) {
                  answer_of_one_generation(&IndexServer::handle_list_symbols, r, s);
              });
    svr_.Post("/inspect-symbol",
              [this](const httplib::Request& r, httplib::Response& s) {
                  answer_of_one_generation(&IndexServer::handle_inspect_symbol, r, s);
              });
    svr_.Post("/browse-file",
              [this](const httplib::Request& r, httplib::Response& s) {
                  answer_of_one_generation(&IndexServer::handle_browse_file, r, s);
              });
    svr_.Post("/show",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_show(r, s);
              });
    svr_.Post("/dict",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_dict(r, s);
              });
    svr_.Post("/changed",
              [this](const httplib::Request& r, httplib::Response& s) {
                  handle_changed(r, s);
              });

    // Generic MCP bridge endpoint: `lci mcp` forwards each stdio JSON-RPC
    // frame here so every stdio client shares this server's warmed index
    // instead of re-indexing per process. The dispatcher blocks until the
    // MCP runtime is ready; 501 tells a bridge this server predates (or
    // never enabled) MCP hosting.
    svr_.Post("/mcp",
              [this](const httplib::Request& r, httplib::Response& s) {
                  if (!mcp_dispatcher_) {
                      s.status = 501;
                      s.set_content("mcp hosting not enabled on this server",
                                    "text/plain");
                      return;
                  }
                  std::string out = mcp_dispatcher_(r.body);
                  if (out.empty()) {
                      s.status = 204;  // notification: no response frame
                      return;
                  }
                  s.set_content(out, "application/json");
              });

    svr_.Post("/worktree",
              [this](const httplib::Request& r, httplib::Response& s) {
                  if (!worktree_adder_) {
                      error_response(s, 501, "this server takes no worktrees");
                      return;
                  }
                  if (const std::string error = worktree_adder_(r.body);
                      !error.empty()) {
                      error_response(s, 409, error);
                      return;
                  }
                  json_response(s, {{"success", true}});
              });

    // Also register GET handlers for endpoints that don't require a body
    svr_.Get("/ping",
             [this](const httplib::Request& r, httplib::Response& s) {
                 handle_ping(r, s);
             });
    svr_.Get("/status",
             [this](const httplib::Request& r, httplib::Response& s) {
                 handle_status(r, s);
             });
    svr_.Get("/stats",
             [this](const httplib::Request& r, httplib::Response& s) {
                 handle_stats(r, s);
             });
}

// -- Response helpers ---------------------------------------------------------

namespace {
std::string language_from_extension(const std::string& path) {
    auto info = language_info_for_path(path);
    if (info.language == LangId::Unknown) return "";
    return std::string(to_string(info.language));
}

/// Replies carry source lines, and a source file need not be UTF-8: a Latin-1
/// comment is enough. dump()'s default handler throws on the first such byte,
/// and httplib turned that into a 500 with an empty body, so one line in one
/// file failed every search that had it in a hit or in a hit's context. Such
/// a byte is sent as U+FFFD instead, as the MCP replies do.
std::string to_reply_text(const nlohmann::json& body) {
    return body.dump(-1, ' ', /*ensure_ascii=*/false,
                     nlohmann::json::error_handler_t::replace);
}
}  // namespace

void IndexServer::json_response(httplib::Response& res,
                                const nlohmann::json& body) {
    res.set_content(to_reply_text(body), "application/json");
    res.status = 200;
}

void IndexServer::error_response(httplib::Response& res, int status,
                                 const std::string& message) {
    nlohmann::json j;
    j["error"] = message;
    res.set_content(to_reply_text(j), "application/json");
    res.status = status;
}

bool IndexServer::require_ready(httplib::Response& res) {
    // Lock-free readiness gate: the engine pointer is an atomic
    // publication flag; index reads below it go through MasterIndex's RCU
    // snapshots (see /callers), so no handler on the read path takes mu_.
    if (!serving()) {
        const std::string failed = index_error();
        error_response(res, 503,
                       failed.empty() ? "index not ready - still indexing"
                                      : failed);
        return false;
    }
    return true;
}

std::string IndexServer::language_from_path(const std::string& path) const {
    return language_from_extension(path);
}

}  // namespace lci
