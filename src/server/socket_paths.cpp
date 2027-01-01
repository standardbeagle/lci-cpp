#include <lci/server/server.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "server_internal.h"

namespace lci {

// -- Socket path helpers ------------------------------------------------------

#ifdef _WIN32
/// On Windows, returns a loopback TCP address "127.0.0.1:<port>".
/// Port is derived deterministically from a hash to avoid collisions.
static constexpr int kWindowsBasePort = 43519;
#endif

uint32_t current_user_id() {
#ifdef _WIN32
    // Use USERNAME env var (set by the OS for every interactive Windows
    // session); fall back to "default" so the function never returns 0
    // for an unidentified user, which could otherwise alias with a
    // user whose hashed name happens to be 0.
    const char* user = std::getenv("USERNAME");
    if (user == nullptr || *user == '\0') {
        user = std::getenv("USER");  // MSYS / Git Bash on Windows
    }
    if (user == nullptr || *user == '\0') {
        user = "default";
    }
    uint32_t h = 2166136261u;  // FNV-1a 32-bit offset basis
    for (const char* p = user; *p != '\0'; ++p) {
        h ^= static_cast<uint32_t>(static_cast<unsigned char>(*p));
        h *= 16777619u;
    }
    return h;
#else
    return static_cast<uint32_t>(::getuid());
#endif
}

uint32_t hash_project_root(const std::string& abs_root) {
    uint32_t h = 0;
    for (char c : abs_root) {
        h = h * 31 + static_cast<uint32_t>(c);
    }
    return h;
}

#ifndef _WIN32
namespace {
// Longest runtime-dir prefix accepted: with "/lci/" and the longest socket name
// ("lci-4294967295-ffffffff.sock", 28 chars) the path stays within sun_path's 107.
constexpr std::size_t kMaxRuntimePrefix = 64;

bool owned_private_dir(const std::filesystem::path& dir) {
    struct stat st{};
    return ::lstat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == ::getuid();
}
}  // namespace
#endif

#ifndef _WIN32
std::string select_user_runtime_dir(const char* xdg_runtime_dir,
                                    const std::filesystem::path& fixed_base,
                                    const std::filesystem::path& temp_base) {
    namespace fs = std::filesystem;
    const std::string uid = std::to_string(static_cast<unsigned>(::getuid()));
    fs::path dir;
    if (xdg_runtime_dir != nullptr && *xdg_runtime_dir != '\0' &&
        std::strlen(xdg_runtime_dir) <= kMaxRuntimePrefix &&
        owned_private_dir(xdg_runtime_dir)) {
        dir = fs::path(xdg_runtime_dir) / "lci";
    } else {
        dir = fixed_base / ("lci-" + uid);
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (!owned_private_dir(dir)) {
        // Someone else owns (or symlinked) the fixed path: fall back to the
        // caller's temp dir rather than trust it. The fallback gets the same
        // check — it used to be returned unverified, so a symlink planted at
        // <temp>/lci-<uid> put the sockets and registry in a dir another
        // user controls.
        const fs::path rejected = dir;
        dir = temp_base / ("lci-" + uid);
        fs::create_directories(dir, ec);
        if (!owned_private_dir(dir)) {
            throw std::runtime_error(
                "no private runtime directory: " + rejected.string() +
                " and " + dir.string() +
                " are each missing, a symlink, or owned by another user");
        }
    }
    // Mode is part of the contract (owner-only sockets): an unchecked chmod
    // left a pre-existing 0777 dir world-writable.
    struct stat st{};
    if (::chmod(dir.c_str(), 0700) != 0 || ::lstat(dir.c_str(), &st) != 0 ||
        (st.st_mode & 0777) != 0700) {
        throw std::runtime_error("cannot make runtime directory " +
                                 dir.string() + " owner-only (0700)");
    }
    return dir.string();
}
#endif

std::string user_runtime_dir() {
#ifndef _WIN32
    // Sockets used to live under temp_directory_path(), i.e. the caller's
    // TMPDIR. TMPDIR differs per caller (worktrack gives every run its own,
    // gate scripts set their own), so two callers of one root missed each
    // other's server and started a second one, and a deep TMPDIR pushed the
    // socket past sun_path: on 2026-10-20 one checkout had three servers and
    // a server that never listened voided agent turns fleet-wide. One fixed
    // per-user place answers both: the kernel's runtime dir when it is short
    // enough, else a fixed /tmp/lci-<uid> (not TMPDIR), checked to be ours.
    return select_user_runtime_dir(std::getenv("XDG_RUNTIME_DIR"), "/tmp",
                                   std::filesystem::temp_directory_path());
#else
    // %TEMP% is already per-user on Windows (sockets are TCP ports there).
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / "lci-registry";
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir.string();
#endif
}

std::string get_socket_path() {
    const uint32_t uid = current_user_id();
#ifdef _WIN32
    // Per-user offset within the 1000-port project window so two users on
    // the same Windows host don't both bind kWindowsBasePort.
    const int port = kWindowsBasePort + static_cast<int>(uid % 1000);
    // 127.0.0.1, not "localhost": the listener binds IPv4 (server.cpp bind
    // path uses "127.0.0.1"), but "localhost" resolves to ::1 first on
    // Windows, so a localhost client hits IPv6 and gets connection-refused.
    return "127.0.0.1:" + std::to_string(port);
#else
    // Format: <user_runtime_dir>/lci-<uid>.sock, e.g. /run/user/1000/lci/lci-1000.sock.
    char buf[64];
    std::snprintf(buf, sizeof(buf), "lci-%u.sock", uid);
    return (std::filesystem::path(user_runtime_dir()) / buf).string();
#endif
}

std::string get_socket_path_for_root(const std::string& root) {
    if (root.empty()) {
        return get_socket_path();
    }
    // Canonical form, the same one the CLI uses to compare a live server's
    // root: hashing the raw absolute path gave `.`, `./` and `$PWD` three
    // sockets, so one tree was indexed by three servers.
    std::error_code ec;
    auto abs_root = std::filesystem::weakly_canonical(
        std::filesystem::absolute(root, ec), ec);
    if (ec) {
        return get_socket_path();
    }
    if (!abs_root.has_filename() && abs_root != abs_root.root_path()) {
        abs_root = abs_root.parent_path();  // drop a trailing separator
    }
    const std::string abs_str = abs_root.string();
    const uint32_t hash = hash_project_root(abs_str);
    const uint32_t uid = current_user_id();
#ifdef _WIN32
    // Combine uid and project hash into the per-port offset so two users
    // on the same project (or the same user across projects) both get
    // distinct ports without overflowing the 1000-slot window.
    const uint32_t mixed = (uid * 2654435761u) ^ hash;
    const int port = kWindowsBasePort + static_cast<int>(mixed % 1000);
    // 127.0.0.1, not "localhost" — see get_socket_path() for the IPv4/::1
    // rationale.
    return "127.0.0.1:" + std::to_string(port);
#else
    // Format: <user_runtime_dir>/lci-<uid>-<hash>.sock, e.g.
    // /run/user/1000/lci/lci-1000-deadbeef.sock. user_runtime_dir() bounds its
    // prefix, so the path fits sun_path whatever the caller's TMPDIR is.
    char buf[64];
    std::snprintf(buf, sizeof(buf), "lci-%u-%08x.sock", uid, hash);
    return (std::filesystem::path(user_runtime_dir()) / buf).string();
#endif
}

}  // namespace lci
