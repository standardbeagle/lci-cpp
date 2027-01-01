#include <lci/server/instance_registry.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include <lci/core/poll.h>
#include <lci/core/portable.h>
#include <lci/server/client.h>
#include <lci/server/server.h>

#include "server_internal.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lci {

uint32_t current_process_id() {
#ifdef _WIN32
    return static_cast<uint32_t>(::GetCurrentProcessId());
#else
    return static_cast<uint32_t>(::getpid());
#endif
}

namespace {

std::string registry_entry_path(const std::string& dir,
                                const std::string& address) {
    char name[64];
    std::snprintf(name, sizeof(name), "lci-srv-%u-%08x.json",
                  current_user_id(), hash_project_root(address));
    return (std::filesystem::path(dir) / name).string();
}

}  // namespace

void IndexServer::publish_registry_entry() {
    if (registry_dir_.empty()) {
        return;
    }
    registry_path_ = registry_entry_path(registry_dir_, socket_path());
    if (!write_registry_file()) {
        registry_path_.clear();
        return;
    }
    last_registry_touch_ns_.store(steady_now_ns(), std::memory_order_release);
}

bool IndexServer::write_registry_file() {
    if (registry_path_.empty()) {
        return false;
    }
    nlohmann::json entry{{"pid", current_process_id()},
                         {"server", serial_},
                         {"address", socket_path()},
                         {"root", config_.project.root}};
    if (others_running_ != nullptr) entry["shares_process"] = true;
    // Write-then-rename so peers scanning the registry never read a torn
    // entry, through an exclusive temp file so a planted symlink is never
    // written through.
    auto err = portable::write_file_atomically(registry_path_, entry.dump(),
                                               0600);
    if (!err.empty()) {
        std::fprintf(stderr,
                     "Warning: cannot write server registry entry %s: %s\n",
                     registry_path_.c_str(), err.c_str());
        return false;
    }
    return true;
}

void IndexServer::evict_excess_peers() {
    const int max_instances = config_.server.max_instances;
    if (registry_dir_.empty() || max_instances <= 0) {
        return;
    }

    // Least-recently-active first, so the eviction victims are the prefix.
    auto live = list_server_instances(registry_dir_, registry_path_);

    // What counts is processes: the servers of one share their index. A
    // process is as recent as the last used of its servers.
    std::vector<std::vector<ServerInstance>> processes;
    for (auto last = live.rbegin(); last != live.rend(); ++last) {
        if (last->shares_process && others_running_ != nullptr &&
            last->pid == current_process_id()) {
            continue;
        }
        const auto same = std::find_if(
            processes.begin(), processes.end(), [&](const auto& servers) {
                return last->shares_process && servers[0].shares_process &&
                       servers[0].pid == last->pid;
            });
        if (same != processes.end()) {
            same->push_back(*last);
        } else {
            processes.push_back({*last});
        }
    }

    // This one counts against the cap too.
    for (size_t kept = static_cast<size_t>(max_instances) - 1;
         kept < processes.size(); ++kept) {
        for (const ServerInstance& victim : processes[kept]) {
            std::string err;
            Client(victim.address).shutdown(false, err);
        }
        // The victim removes its own registry entry on shutdown. Eviction
        // runs only at server startup (reaper_loop's first act), so a victim
        // that ignores the request keeps its slot until some FUTURE server
        // start scans the registry and reaps the entry on ping failure.
    }
}

namespace {

/// True when the process behind an entry that does not answer is still up: a
/// server publishes its entry before its socket accepts, so a scan in that
/// window meets a server that is starting, not a dead one.
bool entry_owner_alive(const ServerInstance& inst) {
#ifdef _WIN32
    HANDLE process =
        ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, inst.pid);
    if (process == nullptr) return false;
    DWORD code = 0;
    const bool alive =
        ::GetExitCodeProcess(process, &code) != 0 && code == STILL_ACTIVE;
    ::CloseHandle(process);
    return alive;
#else
    // A server holds its socket's sidecar lock from before it publishes until
    // it exits. Unlike the pid, the lock cannot be reused by another process.
    if (inst.address.empty()) return false;
    int fd = ::open((inst.address + ".lock").c_str(),
                    O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    const bool held =
        ::flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    ::close(fd);
    return held;
#endif
}

}  // namespace

ServerInstance registered_instance(const std::string& dir,
                                   const std::string& address) {
    ServerInstance inst;
    inst.address = address;
    const std::string path = registry_entry_path(dir, address);
    std::ifstream in(path);
    const auto entry =
        nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (!entry.is_object()) return inst;
    try {
        if (entry.value("address", "") != address) return inst;
        inst.root = entry.value("root", "");
        inst.pid = entry.value("pid", uint32_t{0});
        inst.shares_process = entry.value("shares_process", false);
        inst.entry_path = path;
    } catch (const nlohmann::json::exception&) {
        // Garbage in the entry: the address is still known.
    }
    return inst;
}

bool wait_for_server_exit(const ServerInstance& inst,
                          std::chrono::steady_clock::time_point asked,
                          std::chrono::milliseconds limit) {
    using Clock = std::chrono::steady_clock;
    using std::chrono::milliseconds;
    const auto deadline = asked + limit;
    Client client(inst.address);
    const auto gone = [&] {
        const auto now = Clock::now();
        const auto left =
            std::chrono::duration_cast<milliseconds>(deadline - now);
        client.set_timeout(
            std::clamp(left, milliseconds{100}, milliseconds{1000}));
        std::string err;
        if (const auto ping = client.ping(err)) {
            // A server that was there when it was asked is up for at least the
            // time from then to this ping, however late the answer is read.
            const std::chrono::duration<double> since = now - asked;
            return ping->uptime_seconds < since.count();
        } else if (!entry_owner_alive(inst)) {
            return true;
        }
#ifdef _WIN32
        // No lock to look at here, and a host process can outlive its server:
        // the registry entry is what teardown removes last.
        else if (std::error_code ec;
                 !inst.entry_path.empty() &&
                 !std::filesystem::exists(inst.entry_path, ec)) {
            return true;
        }
#endif
        return false;
    };
    return poll_until(
        gone, std::chrono::duration_cast<milliseconds>(deadline - Clock::now()),
        milliseconds{50});
}

std::vector<ServerInstance> list_server_instances(
    const std::string& dir, const std::string& exclude_entry) {
    char prefix_buf[32];
    std::snprintf(prefix_buf, sizeof(prefix_buf), "lci-srv-%u-",
                  current_user_id());
    const std::string prefix = prefix_buf;

    std::vector<ServerInstance> live;

    std::error_code ec;
    for (const auto& dirent :
         std::filesystem::directory_iterator(dir, ec)) {
        const std::string fname = dirent.path().filename().string();
        if (fname.rfind(prefix, 0) != 0 ||
            (!exclude_entry.empty() && dirent.path() == exclude_entry) ||
            fname.size() < 6 || fname.substr(fname.size() - 5) != ".json") {
            continue;
        }
#ifndef _WIN32
        // Trust only entries this user wrote. The registry should live in a
        // 0700 per-user dir, but enumeration may be pointed at a shared dir;
        // a foreign-owned entry there is at best litter and at worst a
        // forged address steering our shutdown/eviction machinery.
        {
            struct stat entry_st{};
            if (::stat(dirent.path().c_str(), &entry_st) != 0 ||
                entry_st.st_uid != ::getuid()) {
                continue;
            }
        }
#endif
        ServerInstance inst;
        try {
            std::ifstream in(dirent.path());
            const auto entry = nlohmann::json::parse(in);
            inst.address = entry.value("address", "");
            inst.root = entry.value("root", "");
            inst.pid = entry.value("pid", uint32_t{0});
            inst.shares_process = entry.value("shares_process", false);
        } catch (const nlohmann::json::exception&) {
            // Torn/garbage entry: unreadable means unpingable, drop it.
        }
        if (inst.address.empty() || !Client(inst.address).is_server_running()) {
            // Not reachable, so not listed. The entry stays while its server
            // is alive: removing it would hide a server that is starting.
            if (entry_owner_alive(inst)) continue;
            // Dead server (crashed or reaped): its entry is registry litter.
            std::error_code rm_ec;
            std::filesystem::remove(dirent.path(), rm_ec);
            continue;
        }
        std::error_code mt_ec;
        auto mtime = std::filesystem::last_write_time(dirent.path(), mt_ec);
        if (mt_ec) {
            continue;
        }
        inst.last_activity = mtime;
        inst.entry_path = dirent.path().string();
        std::error_code root_ec;
        inst.root_exists =
            !inst.root.empty() && std::filesystem::exists(inst.root, root_ec);
        live.push_back(std::move(inst));
    }

    std::sort(live.begin(), live.end(),
              [](const ServerInstance& a, const ServerInstance& b) {
                  return a.last_activity < b.last_activity;
              });
    return live;
}

}  // namespace lci
