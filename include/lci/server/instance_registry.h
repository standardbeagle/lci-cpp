#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace lci {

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

/// How long `lci shutdown` waits for a server to exit. Longer than the 5 s
/// after which a forced shutdown ends a process whose teardown hangs.
inline constexpr std::chrono::milliseconds kServerExitLimit{10000};

/// What the registry in `dir` says about the server on `address`, read from its
/// own entry: no server is asked. Only the address is set if there is no entry.
ServerInstance registered_instance(const std::string& dir,
                                   const std::string& address);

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

}  // namespace lci
