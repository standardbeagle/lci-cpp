#pragma once

#include <cstdint>
#include <ctime>
#include <filesystem>
#include <string>
#include <string_view>

namespace lci {
namespace portable {

/// Thread-safe gmtime. MSVC only has gmtime_s (reversed args); POSIX has
/// gmtime_r. Returns false if conversion failed.
inline bool gmtime_utc(std::time_t t, std::tm& out) {
#if defined(_WIN32)
    return gmtime_s(&out, &t) == 0;
#else
    return gmtime_r(&t, &out) != nullptr;
#endif
}

/// Thread-safe localtime, same contract as gmtime_utc.
inline bool localtime_local(std::time_t t, std::tm& out) {
#if defined(_WIN32)
    return localtime_s(&out, &t) == 0;
#else
    return localtime_r(&t, &out) != nullptr;
#endif
}

/// Current process id (getpid / _getpid).
int process_id();

/// Fills libstdc++'s lazily written ctype<char> narrow cache on this thread.
/// std::regex construction calls ctype<char>::narrow(char, char), which stores
/// into that shared cache without synchronization, and httplib builds a
/// std::regex per response line, so concurrent HTTP requests race on it.
/// Call before any such thread starts. Idempotent and thread-safe.
void prime_ctype_narrow_cache();

/// Absolute path of the running executable. Throws std::runtime_error on
/// failure (fail fast — no caller has a sane fallback). After an upgrade
/// replaced the file, this is the path of the new one (see
/// installed_executable_path).
std::filesystem::path executable_path();

/// The path to start again for a /proc/self/exe link target. Linux appends
/// " (deleted)" to the target once the file is replaced or removed, so a
/// process that outlived an upgrade could start no server: the name with the
/// suffix never exists. Returns the target without it when that file exists.
std::filesystem::path installed_executable_path(
    const std::filesystem::path& link_target);

/// Locale-independent string->double. Exists because libc++ (macOS) deletes
/// floating-point std::from_chars. Same accept-a-numeric-prefix semantics as
/// from_chars: returns true if a value was parsed, even with trailing bytes.
bool parse_double(std::string_view text, double& out);

/// Sets an environment variable, overwriting any existing value. POSIX setenv
/// / MSVC _putenv_s. Returns true on success.
bool set_env(const char* name, const char* value);

/// Replaces `path` with `data` atomically: writes a fresh, exclusively
/// created temp file beside it (never an existing name, never through a
/// symlink), then renames it over `path`. A predictable `<path>.tmp` opened
/// with ofstream follows a planted symlink and overwrites its target; this
/// helper exists so no writer does that. `mode` is the requested POSIX
/// permission, masked by the umask as with open(2) (ignored on Windows). Returns an empty string on success, else
/// the reason, with the temp file removed.
std::string write_file_atomically(const std::filesystem::path& path,
                                  std::string_view data, unsigned mode);

/// Removes an environment variable (no-op if absent). POSIX unsetenv / MSVC
/// _putenv_s with an empty value. Returns true on success.
bool unset_env(const char* name);

/// Resident memory of THIS process, in bytes. A field is -1 when the
/// platform cannot report it (never a fabricated 0). rss_bytes is VmRSS /
/// WorkingSetSize / resident_size; rss_anon_bytes is Linux RssAnon only —
/// the heap share, excluding file-backed executable and library pages.
struct ProcessMemory {
    int64_t rss_bytes{-1};
    int64_t rss_anon_bytes{-1};
};

/// One reader for every surface that reports process memory (/stats, the
/// server RSS self-cap, MCP index_stats).
ProcessMemory read_process_memory();

}  // namespace portable
}  // namespace lci
