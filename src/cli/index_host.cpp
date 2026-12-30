#include "index_host.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include <lci/cli/commands.h>
#include <lci/indexing/watcher.h>
#include <lci/mcp/runtime.h>
#include <lci/mcp/server.h>
#include <lci/search/search_engine.h>
#include <lci/server/client.h>
#include <lci/server/request_decode.h>
#include <lci/server/server.h>

namespace lci::cli {

/// One root: its HTTP server with its index, and the MCP tools over it.
///
/// The server also answers POST /mcp, so `lci mcp` processes bridge their
/// stdio clients here and share one warmed index per root instead of indexing
/// per stdio process. Tool calls wait on the latch until the index and the
/// analysis runtime are warm.
class IndexHost::ServedRoot {
  public:
    explicit ServedRoot(const Config& cfg)
        : cfg_(cfg),
          server_(cfg_),
          engine_(server_.index(), cfg_.synonyms),
          runtime_(server_.index()),
          tools_(cfg_, server_.index(), &engine_) {
        server_.set_socket_path(get_socket_path_for_root(cfg_.project.root));
        // Servers that the CLI starts are in the per-user instance registry,
        // so the least-recently-active processes get evicted past
        // server.max_instances. Embedded/test servers stay out unless they opt
        // in with their own directory.
        server_.enable_instance_registry(instance_registry_dir());
        // AST-fact side effects are recorded during the server's own index
        // build (wired before start(), which kicks that build off).
        server_.index().set_side_effect_sink(&runtime_.side_effects);
        runtime_.watch_status = [this] { return server_.watch_status(); };
        mcp::register_all_handlers(tools_, &server_.index(), &engine_,
                                   &runtime_);
        tools_.set_readiness_gate([this](std::string& error) {
            want_tools();
            return warm_.wait(error) && server_.index_is_whole(error);
        });
        server_.set_mcp_dispatcher([this](const std::string& line) {
            return tools_.dispatch_wire(line);
        });
    }
    ~ServedRoot() {
        leave();
        if (stopping_.joinable()) stopping_.join();
    }
    ServedRoot(const ServedRoot&) = delete;
    ServedRoot& operator=(const ServedRoot&) = delete;

    IndexServer& server() { return server_; }
    const IndexServer& server() const { return server_; }
    const Config& config() const { return cfg_; }

    bool start() {
        if (!server_.start()) return false;
        warm_thread_ = std::thread([this] { warm_tools(); });
        return true;
    }

    /// Warms the MCP tools once the index is built. Without it they wait for
    /// their first call: many worktrees are only ever asked over the CLI.
    void want_tools() {
        tools_wanted_.store(true);
        tools_wanted_.notify_all();
    }

    /// Starts to stop it, on a thread of its own: it ends when its requests
    /// and its build do. Once it is shared, under the host's mu_.
    void leave() {
        if (stopping_.joinable()) return;
        stopping_ = std::thread([this] {
            if (!stop()) {
                std::fprintf(stderr,
                             "Warning: shutdown did not complete cleanly\n");
            }
            gone_.store(true, std::memory_order_release);
            gone_.notify_all();
        });
    }
    bool leaving() const { return stopping_.joinable(); }
    void wait_until_gone() const { gone_.wait(false); }
    /// Nothing of it runs any more.
    bool gone() const { return gone_.load(std::memory_order_acquire); }

  private:
    bool stop() {
        const bool clean = server_.shutdown();
        // The warmup reads server state and the index; it ends promptly once
        // is_running() is false.
        want_tools();
        if (warm_thread_.joinable()) warm_thread_.join();
        return clean;
    }

    void warm_tools() {
        tools_wanted_.wait(false);
        bool failed = false;
        while (server_.is_running() && !server_.is_ready()) {
            if (!failed) {
                // Answer the waiting tool calls with the reason. A /reindex
                // can still succeed, so keep watching.
                if (auto error = server_.index_error(); !error.empty()) {
                    warm_.finish(std::move(error));
                    failed = true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (server_.is_running() && server_.is_ready()) {
            runtime_.warmup(server_.index());
            warm_.finish({});
        } else if (!failed) {
            warm_.finish("server stopped before its index build completed");
        }
    }

    const Config cfg_;
    IndexServer server_;
    SearchEngine engine_;
    mcp::McpRuntime runtime_;
    mcp::McpServer tools_;
    mcp::WarmupLatch warm_;
    std::atomic<bool> tools_wanted_{false};
    std::thread warm_thread_;
    std::thread stopping_;
    std::atomic<bool> gone_{false};
};

IndexHost::IndexHost() = default;
IndexHost::~IndexHost() { stop(); }

std::string IndexHost::add(const Config& cfg, const ServedRoot* asked) {
    // Windows has no owner-only socket: any local account could have this
    // process index a directory. There each root keeps its own process. So it
    // does when this one was started with a setting that would hold for all.
#ifdef _WIN32
    constexpr bool takes_more = false;
#else
    const bool takes_more = std::getenv("LCI_ERROR_REPORT") == nullptr;
#endif
    const std::string address = get_socket_path_for_root(cfg.project.root);
    const auto patience =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::unique_lock lock(mu_);
    for (;;) {
        const auto same =
            std::find_if(served_.begin(), served_.end(), [&](const auto& root) {
                return root->server().socket_path() == address;
            });
        const auto lives_on = [](const ServedRoot& root) {
            return !root.leaving() && root.server().is_running();
        };
        if (same != served_.end() && lives_on(**same)) return {};
        // Its own end waits for this very request, and a root taken in now
        // would keep a process alive that was told to stop.
        if (asked != nullptr && !lives_on(*asked)) {
            return "the server that was asked is stopping";
        }
        if (same == served_.end()) break;
        // It holds the claim to its socket until tend() has torn it down. Not
        // here: this can be a request that it still answers itself.
        if (std::chrono::steady_clock::now() > patience) {
            return "the server of this root is still stopping";
        }
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        lock.lock();
    }
    if (closed_) return "the server process is stopping";
    auto place = git::place_in_repository(cfg.project.root);
    if (!served_.empty() && (!place || place != place_)) {
        return cfg.project.root + " is no worktree of the repository served here";
    }

    auto added = std::make_shared<ServedRoot>(cfg);
    if (process_ends_with_last_) added->server().keep_address_after_shutdown();
    if (takes_more) {
        added->server().share_process(running_);
        // A hundred worktrees would hold thousands of idle threads.
        if (!served_.empty()) added->server().idle_with_few_workers();
        added->server().set_worktree_adder(
            [this, me = added.get()](const std::string& request) {
                return add_requested(request, me);
            });
    }
    std::vector<std::weak_ptr<ServedRoot>> earlier(served_.begin(),
                                                   served_.end());
    added->server().set_sibling_index([me = added.get(), earlier]()
                                          -> std::shared_ptr<MasterIndex> {
        // Copying one that is being built is worth waiting for, though not for
        // longer than a caller takes to think that this build has stalled.
        const auto patience =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        for (;;) {
            bool building = false;
            for (const auto& other : earlier) {
                const auto root = other.lock();
                if (!root || !root->server().is_running()) continue;
                if (root->server().is_ready()) {
                    return {root, &root->server().index()};
                }
                building |= root->server().index_error().empty();
            }
            if (!building || !me->server().is_running() ||
                me->server().index().stop_requested() ||
                std::chrono::steady_clock::now() > patience) {
                return nullptr;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
    if (!added->start()) return "failed to start server";
    if (served_.empty()) {
        place_ = std::move(place);
        added->want_tools();
    }
    served_.push_back(std::move(added));
    ++*running_;
    return {};
}

std::string IndexHost::add_requested(const std::string& request,
                                     const ServedRoot* asked) {
    const auto body =
        nlohmann::json::parse(request, nullptr, /*allow_exceptions=*/false);
    GlobalFlags flags;
    std::string error;
    if (!server_request::require_object(body, error) ||
        !server_request::optional_string(body, "root", flags.root, error) ||
        !server_request::optional_string(body, "config", flags.config_path,
                                         error) ||
        !server_request::optional_string_array(body, "include", flags.include,
                                               error) ||
        !server_request::optional_string_array(body, "exclude", flags.exclude,
                                               error)) {
        return error;
    }
    if (!std::filesystem::path(flags.root).is_absolute()) {
        return "root must be an absolute path";
    }
    Config cfg;
    error = load_config_with_overrides(flags, cfg);
    return error.empty() ? add(cfg, asked) : error;
}

std::shared_ptr<IndexHost::ServedRoot> IndexHost::too_much_for_memory() {
    constexpr auto kInterval = std::chrono::seconds(5);
    const auto now = std::chrono::steady_clock::now();
    if (served_.empty() || now - memory_checked_ < kInterval) return nullptr;
    memory_checked_ = now;
    int cap = 0;
    for (const auto& root : served_) {
        if (root->leaving()) return nullptr;  // Its memory is still to come.
        const int own = root->config().server.max_rss_mb;
        if (own <= 0) return nullptr;  // One that may take what it needs.
        cap = std::max(cap, own);
    }
    if (own_memory_mb(cap) <= cap) return nullptr;
    for (const auto& root : served_) root->server().forget_commits();
    if (own_memory_mb(cap) <= cap) return nullptr;
    const auto idlest = *std::min_element(
        served_.begin(), served_.end(), [](const auto& a, const auto& b) {
            return a->server().last_activity() < b->server().last_activity();
        });
    std::fprintf(stderr,
                 "lci-server: more memory in use than server.max_rss_mb (%d "
                 "MB) allows; no longer serving %s\n",
                 cap, idlest->config().project.root.c_str());
    return idlest;
}

bool IndexHost::tend() {
    std::vector<std::shared_ptr<ServedRoot>> ended;  // Destroyed without mu_.
    std::lock_guard lock(mu_);
    const auto too_much = too_much_for_memory();
    int running = 0;
    for (const auto& root : served_) {
        if (root == too_much || !root->server().is_running()) root->leave();
        running += !root->leaving();
        if (root->gone()) ended.push_back(root);
    }
    running_->store(running, std::memory_order_release);
    // Only now: until it is gone, add() waits with a new one for its root.
    std::erase_if(served_, [&](const auto& root) {
        return std::find(ended.begin(), ended.end(), root) != ended.end();
    });
    closed_ = served_.empty();
    // The process goes on without them.
    if (!closed_) {
        for (const auto& root : ended) root->server().release_address();
    }
    return !closed_;
}

void IndexHost::stop() {
    std::vector<std::shared_ptr<ServedRoot>> all;
    {
        std::lock_guard lock(mu_);
        closed_ = true;
        running_->store(0, std::memory_order_release);
        all.swap(served_);
        for (const auto& root : all) root->leave();
    }
    // Without mu_: a request to one of them can be waiting in add().
    for (const auto& root : all) root->wait_until_gone();
}

bool join_index_host(const Config& cfg, const GlobalFlags& flags) {
#ifdef _WIN32
    (void)cfg;
    (void)flags;
    return false;
#else
    // A setting of this process that the other one would not know.
    if (std::getenv("LCI_ERROR_REPORT") != nullptr) return false;
    const auto place = git::place_in_repository(cfg.project.root);
    if (!place) return false;
    nlohmann::json request{
        {"root", std::filesystem::absolute(cfg.project.root).string()},
        {"include", flags.include},
        {"exclude", flags.exclude}};
    if (!flags.config_path.empty() && flags.config_path != ".lci.kdl") {
        request["config"] =
            std::filesystem::absolute(flags.config_path).string();
    }
    std::set<uint32_t> asked;
    for (const auto& inst : list_server_instances(instance_registry_dir())) {
        if (!inst.shares_process || asked.contains(inst.pid) ||
            git::place_in_repository(inst.root) != place) {
            continue;
        }
        Client host(inst.address);
        std::string error;
        const auto ping = host.ping(error);
        if (!ping || ping->build_id_value != build_id()) continue;
        asked.insert(inst.pid);
        if (host.add_worktree(request, error)) return true;
        std::fprintf(stderr, "The server of %s does not serve this root: %s\n",
                     inst.root.c_str(), error.c_str());
    }
    return false;
#endif
}

}  // namespace lci::cli
