#include "index_host.h"

#include <lci/cli/commands.h>
#include <lci/core/portable.h>
#include <lci/core/subprocess.h>
#include <lci/server/server.h>
#include <lci/version.h>

#include <nlohmann/json.hpp>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cstdlib>

namespace lci {

namespace {
// Where a detached daemon's stderr goes: beside its socket, inside the
// owner-only runtime directory user_runtime_dir() verified. Empty on
// Windows, where spawn_detached does not honour a log yet.
std::string daemon_log_path(const std::string& socket_path) {
#ifdef _WIN32
    (void)socket_path;
    return {};
#else
    return socket_path + ".log";
#endif
}
}  // namespace
namespace cli {

namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_shutdown_requested{false};

void signal_handler(int /*sig*/) { g_shutdown_requested.store(true); }

/// Seconds since a registry entry was last touched. Activity stamping is
/// throttled to 60s, so this is a coarse "last used", not a precise idle clock.
long long idle_seconds(const ServerInstance& inst) {
    const auto now = std::filesystem::file_time_type::clock::now();
    return std::chrono::duration_cast<std::chrono::seconds>(
               now - inst.last_activity)
        .count();
}

}  // namespace

// -- Instance registry directory ------------------------------------------------

std::string instance_registry_dir() {
    // Registry entries drive shutdown/eviction, so they must not be forgeable
    // by other local users: they share the server sockets' private per-user
    // directory (see user_runtime_dir()).
    return user_runtime_dir();
}

// -- ensure_server_running ----------------------------------------------------

std::vector<std::string> build_server_spawn_argv(const std::string& exe,
                                                 const Config& cfg,
                                                 const GlobalFlags& flags) {
    std::vector<std::string> argv;
    argv.reserve(4 + flags.include.size() * 2 + flags.exclude.size() * 2);
    argv.push_back(exe);
    if (!cfg.project.root.empty() && cfg.project.root != ".") {
        argv.push_back("--root");
        argv.push_back(cfg.project.root);
    }
    if (!flags.config_path.empty() && flags.config_path != ".lci.kdl") {
        const fs::path p(flags.config_path);
        argv.push_back("-c");
        // Match load_config_with_overrides: a user-named relative -c
        // resolves against the cwd; make it absolute so the spawned
        // server reads the same file regardless of its own cwd.
        argv.push_back(p.is_relative() ? fs::absolute(p).string()
                                       : p.string());
    }
    for (const auto& inc : flags.include) {
        argv.push_back("--include");
        argv.push_back(inc);
    }
    for (const auto& exc : flags.exclude) {
        argv.push_back("--exclude");
        argv.push_back(exc);
    }
    argv.push_back("server");
    return argv;
}

#ifndef _WIN32
SocketFileIdentity socket_file_identity(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return {};
    return {static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino),
            true};
}

bool unlink_socket_if_identity(const std::string& path,
                               const SocketFileIdentity& id) {
    if (!id.valid) return false;
    const auto now = socket_file_identity(path);
    if (!now.valid || now.dev != id.dev || now.ino != id.ino) return false;
    return ::unlink(path.c_str()) == 0;
}
#endif

namespace {

int index_stall_timeout_sec(const Config& cfg) {
    return cfg.performance.indexing_timeout_sec > 0
               ? cfg.performance.indexing_timeout_sec
               : 30;
}

// A root in the form two spellings of it share. One that cannot be resolved
// (no permission, say) is compared as it is written.
fs::path comparable_root(const std::string& root) {
    std::error_code ec;
    auto path = fs::weakly_canonical(root, ec);
    if (ec) path = fs::path(root).lexically_normal();
    if (!path.has_filename() && path != path.root_path()) {
        path = path.parent_path();  // drop a trailing separator
    }
    return path;
}

// False if `served`, the root a server reports in /ping, is another project
// than `wanted`. The address alone does not say it: the socket name is a 32-bit
// hash of the root, on Windows one of 1,000 ports, so two roots can share one.
// Binaries that predate the field report no root and are trusted.
bool serves_root(const std::string& served, const std::string& wanted) {
    return served.empty() || comparable_root(served) == comparable_root(wanted);
}

// The address of the live server that registered itself for `root`, or empty.
// The server on that address must say so itself: an entry whose server died can
// name an address that another root's server has taken since.
std::string registered_address_for_root(const std::string& root) {
    for (const auto& inst : list_server_instances(instance_registry_dir())) {
        if (inst.root.empty() || !serves_root(inst.root, root)) continue;
        std::string ping_err;
        const auto ping = Client(inst.address).ping(ping_err);
        if (ping && serves_root(ping->root, root)) return inst.address;
    }
    return {};
}

// A live server can still be building its index: another command started it
// a moment ago, or `lci server --daemon` did. A caller that needs the index
// waits for it the way a caller that starts the server does, instead of
// sending a query that answers 503 (models/README.md F6). A server whose
// /status cannot be read is returned as it is.
std::unique_ptr<Client> await_index(std::unique_ptr<Client> client,
                                    const Config& cfg, ServerWait wait,
                                    std::string& error) {
    if (wait != ServerWait::IndexReady) return client;
    std::string status_err;
    auto status = client->get_status(status_err);
    if (!status || status->ready) return client;
    std::fprintf(stderr,
                 "Index server is still indexing; waiting for it to be "
                 "ready...\n");
    std::string wait_err;
    if (!client->wait_for_ready(
            std::chrono::seconds(index_stall_timeout_sec(cfg)), wait_err)) {
        error = "the index server is running, but its index is not ready: " +
                wait_err;
        return nullptr;
    }
    std::fprintf(stderr, "Index server ready\n");
    return client;
}

}  // namespace

std::unique_ptr<Client> find_server_for_root(const std::string& root,
                                             std::string& address,
                                             std::string& neighbour) {
    address = get_socket_path_for_root(root);
    auto client = std::make_unique<Client>(address);
    std::string ping_err;
    const auto ping = client->ping(ping_err);
    if (ping && serves_root(ping->root, root)) return client;
    if (ping) neighbour = ping->root;
    // This root's server can sit on a different address (the root's string
    // resolved differently at its spawn: symlinks, trailing slashes), and the
    // instance registry records the address each server actually bound.
    address = registered_address_for_root(root);
    if (address.empty()) return nullptr;
    return std::make_unique<Client>(address);
}

std::string served_root(Client& client, const std::string& root) {
    std::string err;
    const auto ping = client.ping(err);
    return ping && !ping->root.empty() ? ping->root : root;
}

const char* server_transport() {
#ifdef _WIN32
    return "tcp";
#else
    return "unix";
#endif
}

nlohmann::json describe_server_endpoint(Client& client,
                                        const std::string& fallback_root) {
    nlohmann::json j;
    j["running"] = true;
    j["address"] = client.address();
    j["transport"] = server_transport();
    std::string err;
    auto ping = client.ping(err);
    j["root"] = ping && !ping->root.empty() ? ping->root : fallback_root;
    for (const auto& inst : list_server_instances(instance_registry_dir())) {
        if (inst.address == client.address()) {
            j["pid"] = inst.pid;
            break;
        }
    }
    if (ping) {
        j["version"] = ping->version;
        j["build_id"] = ping->build_id_value;
        j["stale"] = !ping->build_id_value.empty() &&
                     ping->build_id_value != build_id();
        j["api_version"] = ping->api_version;
    }
    auto status = client.get_status(err);
    j["ready"] = status ? status->ready : false;
    return j;
}

std::unique_ptr<Client> ensure_server_running(const Config& cfg,
                                              const GlobalFlags& flags,
                                              std::string& error,
                                              ServerWait wait,
                                              OtherBuild other_build) {
    std::string socket_path = get_socket_path_for_root(cfg.project.root);
    auto client = std::make_unique<Client>(socket_path);

    if (client->is_server_running()) {
        std::string ping_err;
        auto ping = client->ping(ping_err);

        // Wrong-root guard: a collision used to be silent, and every command
        // searched the OTHER project. Find OUR server through the instance
        // registry (each server records its real address there), and fail
        // loudly if it has none.
        if (ping && !serves_root(ping->root, cfg.project.root)) {
            const std::string own =
                registered_address_for_root(cfg.project.root);
            if (!own.empty()) {
                return await_index(std::make_unique<Client>(own), cfg, wait,
                                   error);
            }
            error = "socket address collision: the server at " + socket_path +
                    " serves root '" + ping->root + "', not '" +
                    cfg.project.root +
                    "', and no registered server for this root is running";
            return nullptr;
        }

        if (other_build == OtherBuild::Restart && ping &&
            !ping->build_id_value.empty() &&
            ping->build_id_value != build_id()) {
            std::fprintf(stderr,
                         "Stale server detected (build %s != %s), "
                         "restarting...\n",
                         ping->build_id_value.c_str(), build_id().c_str());
#ifndef _WIN32
            // Capture the socket's inode BEFORE the stale server exits: a
            // successor can bind the same path inside the exit-wait window,
            // and the unlink below must not remove ITS socket.
            const auto pre_kill_socket = socket_file_identity(socket_path);
#endif
            std::string shutdown_err;
            client->shutdown(false, shutdown_err);
            // Wait for the old server to actually EXIT before touching its
            // socket: unlinking while it still serves orphans it — alive,
            // unreachable, holding the start lock — and the root is dead to
            // new servers until its idle reaper fires (observed as a
            // ~30-minute outage window).
            bool gone = false;
            for (int i = 0; i < 20; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                if (!client->is_server_running()) {
                    gone = true;
                    break;
                }
            }
            if (!gone) {
                std::fprintf(stderr,
                             "Stale server did not exit within 5s; "
                             "continuing with the running (older-build) "
                             "server instead of orphaning it\n");
                return await_index(std::move(client), cfg, wait, error);
            }
#ifndef _WIN32
            unlink_socket_if_identity(socket_path, pre_kill_socket);
#endif
        } else {
            return await_index(std::move(client), cfg, wait, error);
        }
    }

    if (!join_index_host(cfg, flags)) {
        std::fprintf(stderr,
                     "Index server not running, starting in background...\n");

        std::filesystem::path exe;
        try {
            exe = portable::executable_path();
        } catch (const std::runtime_error& e) {
            error = std::string("failed to get executable path: ") + e.what();
            return nullptr;
        }

        std::vector<std::string> argv =
            build_server_spawn_argv(exe.string(), cfg, flags);

        if (!subprocess::spawn_detached(argv, daemon_log_path(socket_path))) {
            error = "failed to spawn background server process";
            return nullptr;
        }
    }

    std::fprintf(stderr, "Waiting for index server to be ready...\n");

    // Two distinct waits, two distinct failures. Conflating them made a
    // healthy server on a large corpus report "did not become ready" when
    // only the INDEX was still building past the timeout.
    //
    // Phase 1 — spawn-ready: the spawned process binds its socket and
    // answers /ping. Corpus-size independent; a healthy spawn is up within
    // seconds, so a small fixed bound is right.
    constexpr auto kSpawnReadyTimeout = std::chrono::seconds(30);
    constexpr auto kSpawnPollInterval = std::chrono::milliseconds(250);
    const auto spawn_deadline =
        std::chrono::steady_clock::now() + kSpawnReadyTimeout;
    bool listening = false;
    while (std::chrono::steady_clock::now() < spawn_deadline) {
        if (client->is_server_running()) {
            listening = true;
            break;
        }
        std::this_thread::sleep_for(kSpawnPollInterval);
    }
    if (!listening) {
        error = "server process did not start listening within 30s";
        return nullptr;
    }
    if (wait == ServerWait::Listening) {
        std::fprintf(stderr, "Index server listening; indexing continues\n");
        return client;
    }

    // Phase 2 — index-ready: wait_for_ready's timeout bounds STALL, not
    // wall clock, so a big corpus that keeps making progress is fine; only
    // a genuinely stuck index trips it.
    int index_timeout_sec = index_stall_timeout_sec(cfg);

    std::string wait_err;
    if (!client->wait_for_ready(std::chrono::seconds(index_timeout_sec),
                                wait_err)) {
        error = "server started, but its index is not ready: " + wait_err;
        return nullptr;
    }

    std::fprintf(stderr, "Index server ready\n");
    return client;
}

std::unique_ptr<Client> ensure_server_running(const Config& cfg,
                                              std::string& error) {
    return ensure_server_running(cfg, GlobalFlags{}, error);
}

// -- Server start -------------------------------------------------------------

int run_server(const GlobalFlags& flags, bool daemon, bool foreground,
               bool json_output) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }

    // -- daemon / foreground resolution -----------------------------------
    //
    // Go cmd/lci/main.go:801-811 declares both; `--foreground` defaults true.
    // We treat `--foreground` as an explicit override: when set, daemon mode
    // is ignored (with a stderr notice on conflict). When neither is set,
    // we run in foreground — matches Go's default + matches user expectation
    // for `lci server` invoked interactively.
    if (daemon && foreground) {
        std::fprintf(stderr,
                     "Note: --foreground overrides --daemon; running in "
                     "foreground for debug.\n");
        daemon = false;
    }

    // `--daemon --json` is the "make sure one is running" call of third-party
    // clients (docs/INTEGRATION.md): it answers with an endpoint or an error,
    // both as JSON, and a server that already serves the root is the answer.
    const bool endpoint_wanted = daemon && json_output;
    const auto endpoint_error = [&](const std::string& error) {
        const nlohmann::json j{
            {"running", false},
            {"address", get_socket_path_for_root(cfg.project.root)},
            {"transport", server_transport()},
            {"root", cfg.project.root},
            {"error", error}};
        std::printf("%s\n", j.dump(2).c_str());
        return 1;
    };
    if (endpoint_wanted) {
        std::string address;
        std::string neighbour;
        if (const auto running = find_server_for_root(cfg.project.root,
                                                      address, neighbour)) {
            auto j = describe_server_endpoint(*running, cfg.project.root);
            j["started"] = false;
            std::printf("%s\n", j.dump(2).c_str());
            return 0;
        }
        if (!neighbour.empty()) {
            return endpoint_error(
                "the server on this root's address serves " + neighbour);
        }
    }

    // One server per root. A second start used to report success (the
    // daemon child's refusal went only to its log) and its failed start
    // removed the live server's socket, orphaning it (models/README.md F5).
    // Refuse here, where the person can see it. (A server that came up since
    // the endpoint check above is what that caller waits for below.)
    if (!endpoint_wanted) {
        const std::string socket_path =
            get_socket_path_for_root(cfg.project.root);
        Client existing(socket_path);
        if (existing.is_server_running()) {
            std::string ping_err;
            auto ping = existing.ping(ping_err);
            const std::string served =
                ping && !ping->root.empty() ? ping->root : cfg.project.root;
            std::cerr << "Error: an index server is already serving "
                      << served << " (socket " << socket_path
                      << "); use 'lci shutdown"
                      << (serves_root(served, cfg.project.root)
                              ? std::string()
                              : " -r \"" + served + '"')
                      << "' to stop it first\n";
            return 1;
        }
    }

    if (daemon) {
        const std::string address = get_socket_path_for_root(cfg.project.root);
        const bool joined = join_index_host(cfg, flags);
        if (joined && !endpoint_wanted) {
            std::printf(
                "Index server of this repository serves this root too\n");
            return 0;
        }

        std::string log_path;
        if (!joined) {
            // Daemonize: spawn a fully detached copy of ourselves running the
            // server loop in the foreground (--foreground short-circuits any
            // config default that might re-enable daemon mode), then return so
            // the launching process exits immediately.
            const auto fail = [&](const std::string& error) {
                if (endpoint_wanted) return endpoint_error(error);
                std::cerr << "Error: " << error << "\n";
                return 1;
            };
            std::filesystem::path exe;
            try {
                exe = portable::executable_path();
            } catch (const std::runtime_error& e) {
                return fail(std::string("failed to get executable path: ") +
                            e.what());
            }

            std::vector<std::string> argv =
                build_server_spawn_argv(exe.string(), cfg, flags);
            argv.push_back("--foreground");

            log_path = daemon_log_path(address);
            if (!subprocess::spawn_detached(argv, log_path)) {
                return fail("failed to spawn background server process");
            }
        }
        if (!endpoint_wanted) {
            std::printf("Index server starting in background at %s",
                        address.c_str());
            if (!log_path.empty()) std::printf(" (log: %s)", log_path.c_str());
            std::printf("\n");
            return 0;
        }

        // A machine caller wants a usable endpoint, so wait for the socket to
        // answer (corpus-independent; the index keeps building — poll /status
        // `ready` for that).
        Client client(address);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!client.is_server_running()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return endpoint_error(
                    "server process did not start listening within 30s" +
                    (log_path.empty() ? std::string()
                                      : " (log: " + log_path + ")"));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        auto j = describe_server_endpoint(client, cfg.project.root);
        j["started"] = true;
        if (!log_path.empty()) j["log"] = log_path;
        std::printf("%s\n", j.dump(2).c_str());
        return 0;
    }

    IndexHost host;
    if (const std::string error = host.add(cfg); !error.empty()) {
        std::cerr << "Error: " << error << "\n";
        return 1;
    }

    std::printf("Index server started successfully\n");
    std::printf("Socket: %s\n",
                get_socket_path_for_root(cfg.project.root).c_str());
    std::printf("Root: %s\n", cfg.project.root.c_str());
    std::printf("\nUse 'lci shutdown' to stop the server\n");

    g_shutdown_requested.store(false);
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // Until a signal comes or every server has ended itself.
    while (!g_shutdown_requested.load() && host.tend()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    if (g_shutdown_requested.load()) {
        std::printf("\nReceived shutdown signal, shutting down...\n");
    } else {
        std::printf("Server shutdown requested\n");
    }
    host.stop();

    std::printf("Server shut down cleanly\n");
    return 0;
}

// -- Shutdown -----------------------------------------------------------------

int run_shutdown(const GlobalFlags& flags, bool force) {
    Config cfg;
    if (std::string err = load_config_with_overrides(flags, cfg); !err.empty()) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }

    std::string socket_path;
    std::string neighbour;
    const auto client =
        find_server_for_root(cfg.project.root, socket_path, neighbour);
    if (!client) {
        std::cerr << "Error: no server is running for root: "
                  << cfg.project.root << "\n";
        if (!neighbour.empty()) {
            std::cerr << "The server on this root's address serves "
                      << neighbour << " and was left running\n";
        }
        return 1;
    }

    std::printf("Shutting down server for root: %s\n",
                cfg.project.root.c_str());

    const ServerInstance target =
        registered_instance(instance_registry_dir(), socket_path);
    std::string shutdown_err;
    if (!client->shutdown(force, shutdown_err)) {
        std::cerr << "Error: failed to shutdown server: " << shutdown_err
                  << "\n";
        return 1;
    }

    const auto accepted = std::chrono::steady_clock::now();
    if (!wait_for_server_exit(target, accepted)) {
        std::cerr << "Error: server did not shut down\n";
        return 1;
    }

    std::printf("Server shut down successfully\n");
    return 0;
}

// -- Fleet-wide listing and shutdown ------------------------------------------

int run_servers(bool json_output) {
    auto live = list_server_instances(instance_registry_dir());

    if (json_output) {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& inst : live) {
            out.push_back({{"pid", inst.pid},
                           {"address", inst.address},
                           {"transport", server_transport()},
                           {"root", inst.root},
                           {"root_exists", inst.root_exists},
                           {"idle_seconds", idle_seconds(inst)}});
        }
        std::printf("%s\n", out.dump(2).c_str());
        return 0;
    }

    if (live.empty()) {
        std::printf("No index servers running\n");
        return 0;
    }

    std::printf("%-8s %-10s %s\n", "PID", "IDLE", "ROOT");
    for (const auto& inst : live) {
        std::printf("%-8u %-10lld %s%s\n", inst.pid, idle_seconds(inst),
                    inst.root.empty() ? "(unknown)" : inst.root.c_str(),
                    inst.root_exists ? "" : "  [root deleted]");
    }
    std::printf("\n%zu server(s). Use 'lci shutdown --all' to stop them.\n",
                live.size());
    return 0;
}

int run_shutdown_all(bool force) {
    auto live = list_server_instances(instance_registry_dir());
    if (live.empty()) {
        std::printf("No index servers running\n");
        return 0;
    }

    int failed = 0;
    std::vector<std::pair<ServerInstance, std::chrono::steady_clock::time_point>>
        asked;
    for (const auto& inst : live) {
        Client client(inst.address);
        std::string err;
        if (!client.shutdown(force, err)) {
            std::fprintf(stderr, "Error: pid %u (%s): %s\n", inst.pid,
                         inst.root.c_str(), err.c_str());
            ++failed;
            continue;
        }
        asked.emplace_back(inst, std::chrono::steady_clock::now());
    }

    // Shutdown is asynchronous on the server side (the handler answers, then a
    // trigger thread tears the listener down), so confirm rather than assume.
    // They all stop at the same time, and each has its limit from when it was
    // asked, so they are not waited for one after the other.
    int survivors = 0;
    for (const auto& [inst, when] : asked) {
        if (!wait_for_server_exit(inst, when)) {
            std::fprintf(stderr, "Error: pid %u did not shut down\n", inst.pid);
            ++survivors;
            continue;
        }
        std::printf("Stopped pid %u  %s\n", inst.pid,
                    inst.root.empty() ? "(unknown root)" : inst.root.c_str());
    }

    if (failed > 0 || survivors > 0) {
        return 1;
    }
    std::printf("\n%zu server(s) shut down\n", live.size());
    return 0;
}

}  // namespace cli
}  // namespace lci
