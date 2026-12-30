#include <lci/server/server.h>

#include "commit_indexes.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <thread>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include <lci/core/poll.h>
#include <lci/core/portable.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/text.h>
#include <lci/pagination.h>
#include <lci/file_info.h>
#include <lci/git/analyzer.h>
#include <lci/git/provider.h>
#include <lci/idcodec.h>
#include <lci/indexing/master_index.h>
#include <lci/indexing/watcher.h>
#include <lci/language_map.h>
#include <lci/search/search_engine.h>
#include <lci/search/search_options.h>
#include <lci/server/client.h>
#include <lci/server/request_decode.h>
#include <lci/version.h>

#include "worker_pool.h"


#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <fstream>

namespace lci {

// -- Socket path helpers ------------------------------------------------------

#ifdef _WIN32
/// On Windows, returns a loopback TCP address "127.0.0.1:<port>".
/// Port is derived deterministically from a hash to avoid collisions.
static constexpr int kWindowsBasePort = 43519;
#endif

namespace {

/// Returns a per-user identifier embedded in the socket path so two users
/// running lci against the same project (or with no project root) get
/// distinct sockets. On POSIX this is the numeric uid from getuid(); on
/// Windows there is no uid, so we hash the username (or the USERNAME env
/// var as a fallback) into the same 32-bit space the project hash uses.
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

/// Own ANONYMOUS RSS in MB from /proc/self/status; -1 when unavailable
/// (non-Linux or unreadable). Used by the reaper's RSS self-cap.
/// RssAnon, not VmRSS, deliberately: file content is copied into per-file
/// heap vectors at index time (include/lci/core/file_content_store.h) --
/// there is no retained mmap -- so nearly all of the index's memory is
/// already anonymous. VmRSS also counts this process's own executable and
/// shared-library file-backed pages, which the kernel can reclaim under
/// pressure and which do not track corpus size; RssAnon isolates the heap
/// growth the cap actually needs to bound. Falls back to VmRSS on kernels
/// without the RssAnon field.
long read_own_rss_mb() {
#if defined(__linux__)
    const auto mem = portable::read_process_memory();
    const int64_t bytes = mem.rss_anon_bytes >= 0 ? mem.rss_anon_bytes
                                                  : mem.rss_bytes;
    return bytes < 0 ? -1 : static_cast<long>(bytes / (1024 * 1024));
#else
    return -1;
#endif
}

/// 32-bit polynomial hash (same algorithm previously used inline) of an
/// absolute project root path. Extracted so the default-path branch can
/// share it with the project-specific branch.
uint32_t hash_project_root(const std::string& abs_root) {
    uint32_t h = 0;
    for (char c : abs_root) {
        h = h * 31 + static_cast<uint32_t>(c);
    }
    return h;
}

uint32_t current_process_id() {
#ifdef _WIN32
    return static_cast<uint32_t>(::GetCurrentProcessId());
#else
    return static_cast<uint32_t>(::getpid());
#endif
}

}  // namespace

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

long own_memory_mb(int cap_mb) {
#if defined(__GLIBC__)
    if (read_own_rss_mb() > cap_mb) malloc_trim(0);
#else
    (void)cap_mb;
#endif
    return read_own_rss_mb();
}

// -- Build ID -----------------------------------------------------------------

std::string build_id() {
    // Compile-time build ID from date and time macros.
    static const std::string id = [] {
        std::string raw = std::string(__DATE__) + " " + __TIME__;
        uint32_t h = 0;
        for (char c : raw) {
            h = h * 31 + static_cast<uint32_t>(c);
        }
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%08x", h);
        return std::string(buf);
    }();
    return id;
}

namespace {
std::string language_from_extension(const std::string& path) {
    auto info = language_info_for_path(path);
    if (info.language == LangId::Unknown) return "";
    return std::string(to_string(info.language));
}

// LCI_DEBUG_INDEX_DELAY_MS=<n>: the server waits n ms (capped at 10 min)
// before its initial index build. A manual-testing and test hook for the
// window in which the server listens but its index is not ready, which a
// fast machine otherwise closes before anything can be observed. Unset,
// malformed or non-positive: no delay.
std::chrono::milliseconds debug_index_delay() {
    const char* raw = std::getenv("LCI_DEBUG_INDEX_DELAY_MS");
    if (raw == nullptr || *raw == '\0') return std::chrono::milliseconds{0};
    char* end = nullptr;
    const long long ms = std::strtoll(raw, &end, 10);
    if (end == raw || *end != '\0' || ms <= 0) {
        return std::chrono::milliseconds{0};
    }
    return std::chrono::milliseconds{std::min(ms, 600000LL)};
}

}  // namespace

// -- IndexServer construction -------------------------------------------------

IndexServer::IndexServer(const Config& config)
    : config_(config),
      owned_indexer_(std::make_unique<MasterIndex>(config)),
      indexer_(owned_indexer_.get()),
      commits_(std::make_unique<CommitIndexes>(*indexer_)) {
    portable::prime_ctype_narrow_cache();
}

IndexServer::IndexServer(const Config& config,
                         MasterIndex& indexer,
                         SearchEngine* search_engine)
    : config_(config),
      indexer_(&indexer),
      commits_(std::make_unique<CommitIndexes>(indexer)) {
    if (search_engine != nullptr) {
        // The caller owns the engine: hold it without ownership.
        search_engine_.store(std::shared_ptr<SearchEngine>(
                                 search_engine, [](SearchEngine*) {}),
                             std::memory_order_release);
    }
    portable::prime_ctype_narrow_cache();
}

IndexServer::~IndexServer() {
    shutdown();
}

// -- Watch pipeline ------------------------------------------------------------

/// Starts the watch path. No-op when watch_mode is off, a pipeline is already
/// running, or shutdown() has closed the path. It starts BEFORE the startup build reads its first file:
/// a file changed after the scan read it would otherwise have no event left
/// to correct the index (models/README.md F1). Events that arrive while a
/// bulk run holds the index are queued; the pipeline plans and applies them
/// once the run has published (WatchPipeline::on_rebuild).
void IndexServer::start_watch_pipeline() {
    if (!config_.index.watch_mode) return;
    std::lock_guard lock(watch_mu_);
    if (watch_closed_ || watch_pipeline_) return;
    auto pipeline = std::make_unique<WatchPipeline>(config_, *indexer_);
    if (!pipeline->start()) return;
    watch_pipeline_ = std::move(pipeline);
}

/// Stops and destroys the watch pipeline, if any.
void IndexServer::stop_watch_pipeline() {
    std::unique_ptr<WatchPipeline> pipeline;
    {
        std::lock_guard lock(watch_mu_);
        pipeline = std::move(watch_pipeline_);
    }
    // Destroyed outside the lock: the destructor joins the pipeline's threads.
}

bool IndexServer::is_watching() const {
    std::lock_guard lock(watch_mu_);
    return watch_pipeline_ != nullptr;
}

std::optional<WatchStatus> IndexServer::watch_status() const {
    std::lock_guard lock(watch_mu_);
    if (!watch_pipeline_) return std::nullopt;
    return WatchStatus{watch_pipeline_->pending_event_count()};
}

// -- Configuration ------------------------------------------------------------

void IndexServer::set_socket_path(const std::string& path) {
    socket_path_ = path;
}

std::string IndexServer::socket_path() const {
    if (!socket_path_.empty()) {
        return socket_path_;
    }
    return get_socket_path();
}

void IndexServer::set_build_id_override(const std::string& id) {
    build_id_override_ = id;
}

void IndexServer::enable_instance_registry(const std::string& dir) {
    registry_dir_ = dir;
}

void IndexServer::publish_engine(std::shared_ptr<SearchEngine> engine) {
    // Over a half-written index the reason stands: nothing is served.
    // Asked under the lock: a build marks the index first and reports after, so
    // its reason comes either after this or with the mark already set.
    if (engine != nullptr) {
        std::lock_guard lock(index_error_mu_);
        if (!indexer_->incomplete()) {
            index_error_.clear();
            index_failed_at_ns_.store(0, std::memory_order_release);
        }
    }
    std::unique_lock engine_lock(mu_);
    search_engine_.store(std::move(engine), std::memory_order_release);
}

std::string IndexServer::index_error() const {
    const auto reason = [this] {
        std::lock_guard lock(index_error_mu_);
        return index_error_;
    };
    std::string error = reason();
    if (error.empty() && indexer_->incomplete() &&
        !indexing_active_.load(std::memory_order_acquire)) {
        // A build that broke off since the first look wrote its reason before
        // it stopped being active.
        error = reason();
        // Looked at again: a repeated build may just have succeeded.
        if (error.empty() && indexer_->incomplete()) {
            error = "the index build failed and left the index incomplete";
        }
    }
    return error;
}

void IndexServer::set_index_error(std::string reason) {
    const bool failed = !reason.empty();
    if (failed) {
        std::fprintf(stderr, "lci-server: %s\n", reason.c_str());
    }
    {
        std::lock_guard lock(index_error_mu_);
        index_error_ = std::move(reason);
        index_failed_at_ns_.store(
            failed
                ? std::chrono::steady_clock::now().time_since_epoch().count()
                : 0,
            std::memory_order_release);
    }
    // After the reason is readable: a caller that sees no build running must
    // also see why.
    if (failed) indexing_active_.store(false, std::memory_order_release);
}

void IndexServer::report_first_build_failure(std::string reason) {
    // swap_indexing_thread holds this lock from the cancel to the new thread.
    std::lock_guard<std::mutex> lock(indexing_thread_mu_);
    if (indexing_thread_.joinable()) return;
    set_index_error(std::move(reason));
}

bool IndexServer::index_is_whole(std::string& error) const {
    if (!indexer_->incomplete()) return true;
    error = index_error();
    if (error.empty()) error = "index not ready - still indexing";
    return false;
}

bool IndexServer::run_build(const std::function<bool()>& build,
                            std::string& error) {
    try {
        if (build()) return true;
        error = "the index build failed: " + indexer_->build_error();
    } catch (const std::exception& e) {
        error = std::string("the index build failed: ") + e.what();
    }
    return false;
}

void IndexServer::set_search_engine(SearchEngine* engine) {
    // The caller owns the engine: hold it without ownership.
    publish_engine(engine == nullptr
                       ? nullptr
                       : std::shared_ptr<SearchEngine>(engine,
                                                       [](SearchEngine*) {}));
    // Publishing a live engine means the external index build finished;
    // clearing one means a rebuild is in flight again. A build of the server's
    // own (a /reindex since) says itself when it is over.
    {
        std::lock_guard<std::mutex> lock(build_end_mu_);
        engine_waits_for_build_ = engine != nullptr && own_build_running_;
        if (!engine_waits_for_build_) {
            indexing_active_.store(engine == nullptr,
                                   std::memory_order_release);
        }
    }
    if (engine != nullptr) {
        // External build just went live: the watch path starts now (and
        // only now — incremental writes must never race the build).
        start_watch_pipeline();
    }
}

bool IndexServer::serving() const {
    return engine_published() && !indexer_->incomplete();
}

bool IndexServer::is_running() const {
    return running_.load(std::memory_order_acquire);
}

// -- Server lifecycle ---------------------------------------------------------

#ifndef _WIN32
namespace {

/// True if a Unix socket path has a live listener (a bounded raw connect —
/// no Client machinery, cheap enough to run per candidate in the reaper).
bool unix_socket_alive(const std::string& path) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return true;  // cannot tell: assume alive, never unlink
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return true;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr),
                       sizeof(addr));
    ::close(fd);
    return rc == 0;
}

/// Removes this user's dead lci socket files (and their sidecar locks)
/// from user_runtime_dir(). Killed one-shot MCP processes leak one socket each;
/// dozens were observed accumulated. A file is dead only when nothing
/// answers a connect AND its sidecar lock is free (a starting server holds
/// the lock before it binds).
void reap_stale_sockets(const std::string& own_sock) {
    namespace fs = std::filesystem;
    char prefix[32];
    std::snprintf(prefix, sizeof(prefix), "lci-%u-", current_user_id());
    std::error_code ec;
    for (const auto& entry :
         fs::directory_iterator(fs::path(user_runtime_dir()), ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) != 0) continue;
        if (name.size() < 5 || name.substr(name.size() - 5) != ".sock")
            continue;
        const std::string path = entry.path().string();
        if (path == own_sock) continue;
        if (unix_socket_alive(path)) continue;

        const std::string lock_path = path + ".lock";
        int lfd = ::open(lock_path.c_str(),
                         O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (lfd < 0) continue;
        if (::flock(lfd, LOCK_EX | LOCK_NB) != 0) {
            ::close(lfd);  // a starting server owns this path
            continue;
        }
        // The lock file stays. Unlinking a lock another process may have
        // open splits it in two: a holder of the unlinked inode and a later
        // opener of a fresh one would both "own" this socket path.
        std::error_code rm_ec;
        fs::remove(path, rm_ec);
        ::close(lfd);
    }
}

}  // namespace
#endif

void IndexServer::set_mcp_dispatcher(
    std::function<std::string(const std::string&)> d) {
    mcp_dispatcher_ = std::move(d);
}

void IndexServer::set_self_stop_callback(std::function<void(const char*)> cb) {
    self_stop_cb_ = std::move(cb);
}

bool IndexServer::start() {
    std::lock_guard lifecycle_lock(lifecycle_mu_);
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return false;  // already running
    }
    listener_stop_issued_.store(false, std::memory_order_release);
    listener_bind_failed_.store(false, std::memory_order_release);
    self_stop_notified_.store(false, std::memory_order_release);

    {
        std::lock_guard lock(shutdown_mu_);
        shutdown_requested_ = false;
    }
    shutdown_triggered_.store(false, std::memory_order_release);
    {
        std::lock_guard lock(watch_mu_);
        watch_closed_ = false;
    }
    commits_->open();

    auto sock = socket_path();

#ifndef _WIN32
    // Claim the socket path FIRST via flock on a sidecar lock file. The
    // liveness probe and the unlink+bind below are not atomic: two servers
    // starting concurrently could both pass the probe and bind the same
    // path — the later bind owns the inode, the earlier keeps serving an
    // orphaned socket (three LISTENers on one path were observed live).
    // The kernel drops flock on process death, so no stale-pid handling.
    {
        const std::string lock_path = sock + ".lock";
        // O_NOFOLLOW: the lock path lives in a world-writable temp dir;
        // a pre-planted symlink must not let us open (and flock) an
        // attacker-chosen target. ELOOP degrades to the probe-only
        // guard below rather than refusing to serve.
        int fd = ::open(lock_path.c_str(),
                        O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            // Zombie-holder grace: a live process can hold the lock while
            // serving NOTHING — its socket unlinked out from under it (the
            // stale-restart orphan class). A starting server binds within
            // moments of taking the lock and the stale-socket reaper holds
            // it for microseconds, so keep retrying the lock through a short
            // grace: a transient holder releases it and this server starts
            // GUARDED. Only a holder that keeps the lock for the whole grace
            // with no listener is a zombie; refusing forever would turn one
            // orphan into a root-wide outage, so proceed unguarded (loudly):
            // the zombie has no listener to orphan.
            bool holder_serves = unix_socket_alive(sock);
            bool acquired = false;
            const auto grace_end =
                std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!holder_serves && !acquired &&
                   std::chrono::steady_clock::now() < grace_end) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                acquired = ::flock(fd, LOCK_EX | LOCK_NB) == 0;
                if (!acquired) holder_serves = unix_socket_alive(sock);
            }
            if (!acquired) {
                ::close(fd);
                if (holder_serves) {
                    std::fprintf(stderr,
                                 "Error: another index server is starting or "
                                 "already serving %s\n",
                                 sock.c_str());
                    running_.store(false, std::memory_order_release);
                    return false;
                }
                std::fprintf(stderr,
                             "Warning: socket lock for %s is held by a "
                             "process with no listener (orphaned server); "
                             "starting unguarded\n",
                             sock.c_str());
                fd = -1;
            }
        }
        // fd < 0 (lock file uncreatable) degrades to the probe-only guard
        // below rather than refusing to serve.
        socket_lock_fd_ = fd;
    }
#endif

    // A live listener on this address means another server already owns this
    // root (e.g. one from a build predating the sidecar lock). Unlinking/
    // rebinding would silently orphan it (its socket file vanishes while
    // the process keeps serving an unreachable inode), so refuse instead of
    // stealing the address.
    {
        Client probe(sock);
        probe.set_timeout(std::chrono::milliseconds{500});
        if (probe.is_server_running()) {
            std::fprintf(stderr,
                         "Error: another index server is already serving %s\n",
                         sock.c_str());
            release_address();
            running_.store(false, std::memory_order_release);
            return false;
        }
    }

#ifndef _WIN32
    // Remove stale socket file (Unix domain socket only), and this user's
    // other dead lci sockets while here — killed processes leak them.
    std::error_code ec;
    std::filesystem::remove(sock, ec);
    reap_stale_sockets(sock);
#endif

    if (!handlers_registered_) {
        register_handlers();
        handlers_registered_ = true;
    }
    start_time_ = std::chrono::steady_clock::now();

    // Start background indexing if we own the index. The thread is
    // tracked (not detached) so shutdown() can signal cancellation via
    // MasterIndex::request_stop() and join cleanly. Detaching here
    // would leave indexing running after the server destructor returned
    // and could touch freed members.
    //
    // The lambda mirrors handle_reindex: a cancelled run (stop
    // requested) leaves `indexing_active_` set so the superseding
    // /reindex thread is responsible for clearing it; a clean shutdown
    // clears the flag so /status reports accurately.
    if (owned_indexer_ &&
        !engine_published()) {
        set_index_error({});  // A restart builds again.
        indexing_active_.store(true, std::memory_order_release);
        swap_indexing_thread([this, delay = debug_index_delay()] {
            std::string error;
            const bool indexed = run_build(
                [this, delay] {
                    // Watch first, then scan: an edit made while the build
                    // runs is queued now and applied once the build has
                    // published.
                    start_watch_pipeline();

                    // Manual-testing hook: hold the initial build back so the
                    // "listening, index not ready" window can be observed on
                    // demand. Waits in short steps so shutdown and
                    // cancellation stay prompt.
                    const auto delay_end =
                        std::chrono::steady_clock::now() + delay;
                    while (std::chrono::steady_clock::now() < delay_end &&
                           running_.load(std::memory_order_acquire) &&
                           !indexer_->stop_requested()) {
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(50));
                    }
                    const auto sibling =
                        sibling_index_ ? sibling_index_() : nullptr;
                    // The build forgets a stop from before it.
                    if (!running_.load(std::memory_order_acquire) ||
                        indexer_->stop_requested()) {
                        return false;
                    }
                    return indexer_->index_directory(config_.project.root,
                                                     sibling.get());
                },
                error);

            if (indexer_->stop_requested()) {
                return;
            }
            if (!running_.load(std::memory_order_acquire)) {
                indexing_active_.store(false, std::memory_order_release);
                return;
            }
            if (!indexed) {
                // No engine: one over the empty index answered every query
                // with "no matches", which reads as an answer.
                set_index_error(std::move(error));
                return;
            }

            publish_engine(std::make_shared<SearchEngine>(*indexer_));
            indexing_active_.store(false, std::memory_order_release);
        });
    } else if (!engine_published()) {
        // Externally-owned index with no engine yet: the owner is building
        // the index and will publish via set_search_engine(). Report the
        // build as active so /status is truthful and the idle reaper does
        // not count the build as idleness. The watch path starts now, before
        // that build reads its files (see start_watch_pipeline).
        indexing_active_.store(true, std::memory_order_release);
        start_watch_pipeline();
    } else {
        // Externally-managed index, already built: the watch path can
        // start immediately.
        start_watch_pipeline();
    }

    // Publish the registry entry BEFORE the listener starts accepting:
    // every non-/ping request runs touch_activity, which reads
    // registry_path_, so assigning it after requests are already being
    // served is a data race on a plain std::string (UB). Publishing first
    // means handler threads only ever observe the final value. A failed
    // start removes the entry again in shutdown_locked().
    last_activity_ns_.store(
        std::chrono::steady_clock::now().time_since_epoch().count(),
        std::memory_order_release);
    publish_registry_entry();

#ifdef _WIN32
    // On Windows, use loopback TCP. Parse "127.0.0.1:<port>" from sock.
    int win_port = 0;
    auto colon_pos = sock.rfind(':');
    if (colon_pos != std::string::npos) {
        auto port = std::string_view(sock).substr(colon_pos + 1);
        const char* first = port.data();
        const char* last = first + port.size();
        auto [end, ec] = std::from_chars(first, last, win_port);
        if (ec != std::errc{} || end != last) win_port = 0;
    }
    if (win_port <= 0 || win_port > 65535) {
        running_.store(false, std::memory_order_release);
        shutdown_locked();
        release_address();
        return false;
    }

    listen_thread_ = std::thread([this, win_port] {
        if (!svr_.bind_to_port("127.0.0.1", win_port)) {
            std::fprintf(stderr, "Error: cannot listen on 127.0.0.1:%d\n",
                         win_port);
            running_.store(false, std::memory_order_release);
            listener_bind_failed_.store(true, std::memory_order_release);
            return;
        }
        svr_.listen_after_bind();
    });

    bool ready = false;
    for (;;) {
        if (svr_.is_running()) {
            ready = true;
            break;
        }
        if (listener_bind_failed_.load(std::memory_order_acquire)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    if (!ready && listen_thread_.joinable()) {
        // The listener thread has finished (bind failed); join it here so
        // shutdown_locked's join is a no-op and never parks on startup.
        listen_thread_.join();
    }
#else
    // On Unix, listen on a Unix domain socket.
    svr_.set_address_family(AF_UNIX);

    listen_thread_ = std::thread([this, sock] {
        std::error_code ec2;
        std::filesystem::remove(sock, ec2);

        // Bind under a restrictive umask so the socket is never reachable
        // by group/other users, not even in the window between bind and
        // the chmod below (the socket lives in a world-writable temp
        // dir).
        const mode_t old_umask = ::umask(0077);
        // For AF_UNIX, port is ignored but must be non-zero to avoid
        // getsockname() fallback in bind_internal().
        const bool bound = svr_.bind_to_port(sock, 80);
        ::umask(old_umask);
        if (!bound) {
            std::fprintf(stderr, "Error: cannot listen on %s\n", sock.c_str());
            running_.store(false, std::memory_order_release);
            listener_bind_failed_.store(true, std::memory_order_release);
            return;
        }

        // Record which inode we bound, at once, so shutdown unlinks OUR
        // socket and only ours: a restart race can put a successor server's
        // freshly bound socket at the same path before this server's
        // teardown reaches the unlink, and a server that never bound must
        // not unlink at all.
        {
            struct stat st{};
            if (::stat(sock.c_str(), &st) == 0) {
                bound_socket_ino_.store(static_cast<uint64_t>(st.st_ino),
                                        std::memory_order_release);
            }
        }

        // The socket mode is the only guard keeping other local users off
        // this server (the socket lives in a world-writable temp dir). If it
        // cannot be restricted, refuse to serve rather than silently serving
        // a user-readable socket.
        if (chmod(sock.c_str(), 0600) != 0) {
            std::fprintf(stderr,
                         "Error: cannot restrict socket permissions on %s\n",
                         sock.c_str());
            running_.store(false, std::memory_order_release);
            listener_bind_failed_.store(true, std::memory_order_release);
            return;
        }

        svr_.listen_after_bind();
    });

    bool ready = false;
    for (;;) {
        if (svr_.is_running()) {
            ready = true;
            break;
        }
        if (listener_bind_failed_.load(std::memory_order_acquire)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    if (!ready && listen_thread_.joinable()) {
        // The listener thread has finished (bind/chmod failed); join it
        // here so shutdown_locked's join is a no-op and a failed start
        // never hangs behind a listener that is still starting.
        listen_thread_.join();
    }
#endif

    if (!ready) {
        running_.store(false, std::memory_order_release);
        shutdown_locked();
        release_address();
        return false;
    }

    // Lifecycle reaper: idle-exit, root-gone exit, and (registry enabled)
    // startup eviction of least-recently-active peers. Root-gone covers both
    // a root deleted after start and a root that never existed at all --
    // there is no useful index to serve either way, and self-exit is
    // transparent (the client respawns on the next command).
    reaper_thread_ = std::thread([this] { reaper_loop(); });

    return true;
}

void IndexServer::forget_commits() { commits_->forget(); }

void IndexServer::wait() {
    std::unique_lock lock(shutdown_mu_);
    shutdown_cv_.wait(lock, [this] { return shutdown_requested_; });
}

bool IndexServer::shutdown() {
    std::lock_guard lifecycle_lock(lifecycle_mu_);
    {
        // Only here, not in shutdown_locked(): after a failed start() the
        // owner may still publish its engine and have its index watched.
        std::lock_guard lock(watch_mu_);
        watch_closed_ = true;
    }
    commits_->close();
    const bool clean = shutdown_locked();
    if (!keeps_address_) release_address();
    return clean;
}

void IndexServer::release_address() {
#ifndef _WIN32
    if (socket_lock_fd_ >= 0) {
        ::close(socket_lock_fd_);
        socket_lock_fd_ = -1;
    }
#endif
}

void IndexServer::stop_listener_once() {
    // See listener_stop_issued_ in the header: exactly one svr_.stop() per
    // listen, or the loser of a self-stop/shutdown race hits httplib's
    // debug assert (svr_sock_ already INVALID, is_running_ still true).
    if (!listener_stop_issued_.exchange(true, std::memory_order_acq_rel)) {
        svr_.stop();
    }
}

bool IndexServer::shutdown_locked() {
    running_.store(false, std::memory_order_release);

    // Shutdown gate order: cancel_indexing -> stop_watch_pipeline ->
    // stop_listener_once. A bulk reindex holds MasterIndex::bulk_mu_ for
    // its whole run and the watch pipeline's debounce timer blocks on it,
    // so stopping the pipeline before cancelling the run parks teardown
    // until the bulk window closes on its own; cancelling first lets the
    // timer thread (and the indexing thread) drain immediately.
    cancel_indexing_thread();
    stop_watch_pipeline();

    stop_listener_once();

    if (listen_thread_.joinable()) {
        listen_thread_.join();
    }

    // Handlers are now quiesced (no new /shutdown can spawn a trigger). Join
    // the deferred-shutdown thread before tearing down the members it touches.
    if (shutdown_trigger_.joinable()) {
        shutdown_trigger_.join();
    }

    // Wake the reaper (its wait predicate observes running_ == false) and
    // join it before teardown touches members it reads.
    if (reaper_thread_.joinable()) {
        shutdown_cv_.notify_all();
        reaper_thread_.join();
    }

#ifndef _WIN32
    // Remove the socket file (Unix domain socket only) — but only if this
    // server bound one and the path still holds that inode. During a
    // stale-server restart a successor can bind the same path before this
    // teardown runs; unlinking blindly would orphan the successor (running
    // but unreachable). A server that never bound (its start was refused
    // because another server holds the path) owns no socket file: removing
    // the path then orphaned the live server (models/README.md F5).
    {
        const std::string sock = socket_path();
        struct stat st{};
        const uint64_t bound = bound_socket_ino_.load(std::memory_order_acquire);
        if (bound != 0 && ::stat(sock.c_str(), &st) == 0 &&
            static_cast<uint64_t>(st.st_ino) == bound) {
            std::error_code ec;
            std::filesystem::remove(sock, ec);
        }
        bound_socket_ino_.store(0, std::memory_order_release);
    }

    // The claim to the address is still held, and the caller releases it: a
    // successor blocked in start()'s flock proceeds only once our socket file
    // is gone. The lock file itself is never unlinked: a successor that locked
    // a fresh inode while an earlier server still held the old one would run
    // beside it.
#endif

    if (!registry_path_.empty()) {
        // Same successor race as the socket: the registry filename is
        // derived from the address, so a successor republishes the same
        // path. Only remove the entry if it still names this process.
        bool ours = true;
        try {
            std::ifstream in(registry_path_);
            const auto entry = nlohmann::json::parse(in);
            ours = entry.value("pid", uint32_t{0}) == current_process_id() &&
                   entry.value("server", uint64_t{0}) == serial_;
        } catch (const nlohmann::json::exception&) {
            // Unreadable entry is litter regardless of owner.
        }
        if (ours) {
            std::error_code reg_ec;
            std::filesystem::remove(registry_path_, reg_ec);
        }
        registry_path_.clear();
    }

    // Signal waiters
    {
        std::lock_guard lock(shutdown_mu_);
        shutdown_requested_ = true;
    }
    shutdown_cv_.notify_all();
    torn_down_->store(true, std::memory_order_release);

    return true;
}

void IndexServer::cancel_indexing_thread() {
    swap_indexing_thread(nullptr);
}

void IndexServer::swap_indexing_thread(std::function<void()> body) {
    // Atomic cancel-and-replace: serialised on `indexing_thread_mu_`
    // so two concurrent callers cannot race to overwrite a joinable
    // thread (overwriting a joinable thread calls std::terminate), and
    // the new run starts only after the prior run has been fully joined.
    // Without joining under the lock, the displaced thread keeps running
    // concurrently with the new one and both contend on
    // `index_directory()` — the second loses the is_indexing_ CAS and
    // returns silently, leaving the index in the state produced by the
    // cancelled run.
    //
    // The new run's thread is created HERE, after the cancel. Callers used
    // to hand in an already-started std::thread, so the cancel meant for
    // the prior run could land on the new one: a /reindex right after
    // another one finished cancelled itself mid-run, left indexing_active_
    // set for a successor that never came, and the server answered "not
    // ready" for good.
    //
    // The body does not acquire `indexing_thread_mu_`, so holding it
    // across the join cannot deadlock. Reindex requests queued behind a
    // long-running prior run wait their turn here, which is the desired
    // behaviour: the user's intent is "discard the in-flight run, run
    // again from scratch", and that requires ordering.
    //
    // Shutdown safety: if `running_` is false the server is shutting
    // down (or already torn down). Refuse to start a new run — it would
    // leave a joinable thread alive past `~IndexServer` and trigger
    // `std::terminate` from the member destructor. This closes the race
    // where an in-flight handler's call here lands after shutdown's
    // `cancel_indexing_thread()` has already drained the slot.
    std::lock_guard<std::mutex> lock(indexing_thread_mu_);
    if (indexing_thread_.joinable()) {
        // Forward cooperative cancellation into the active pipeline
        // so the worker pool, scanner, and integrator exit at their
        // next checkpoint instead of running to completion.
        if (indexer_ != nullptr) {
            indexer_->request_stop();
        }
        indexing_thread_.join();
    }
    if (!body || !running_.load(std::memory_order_acquire)) return;
    if (indexer_ != nullptr) indexer_->forget_stop();
    // The prior run may have reported its failure after the caller said that a
    // build runs: that is not the new one's.
    {
        std::lock_guard<std::mutex> build_lock(build_end_mu_);
        engine_waits_for_build_ = false;
        own_build_running_ = true;
        indexing_active_.store(true, std::memory_order_release);
    }
    set_index_error({});
    indexing_thread_ = std::thread([this, body = std::move(body)] {
        body();
        std::lock_guard<std::mutex> build_lock(build_end_mu_);
        own_build_running_ = false;
        if (engine_waits_for_build_) {
            engine_waits_for_build_ = false;
            indexing_active_.store(false, std::memory_order_release);
        }
    });
}

// -- Lifecycle reaper ---------------------------------------------------------

namespace {

// Registry-file mtime is the cross-process LRU key for eviction; refreshing
// it on every request would be an fs write per request, so throttle.
constexpr int64_t kRegistryTouchIntervalNs = 60'000'000'000;  // 60s
// How long a server outlives its failed startup build. Clients that wait for
// the index poll /status every 100 ms.
constexpr int64_t kFailedBuildLingerNs = 5'000'000'000;  // 5s

int64_t steady_now_ns() {
    return std::chrono::steady_clock::now().time_since_epoch().count();
}

}  // namespace

void IndexServer::set_reaper_timing_for_test(
    std::chrono::milliseconds tick, std::chrono::milliseconds idle_timeout) {
    reaper_tick_ = tick;
    idle_timeout_for_test_ = idle_timeout;
}

void IndexServer::touch_activity() {
    const int64_t now_ns = steady_now_ns();
    last_activity_ns_.store(now_ns, std::memory_order_release);

    if (registry_path_.empty()) {
        return;
    }
    int64_t last = last_registry_touch_ns_.load(std::memory_order_acquire);
    if (now_ns - last < kRegistryTouchIntervalNs) {
        return;
    }
    // CAS so concurrent handlers don't all hit the filesystem.
    if (last_registry_touch_ns_.compare_exchange_strong(
            last, now_ns, std::memory_order_acq_rel)) {
        std::error_code ec;
        std::filesystem::last_write_time(
            registry_path_, std::filesystem::file_time_type::clock::now(), ec);
        if (ec) {
            // The entry was reaped (e.g. one missed /ping during a peer scan
            // delisted us). Republish so a live server never stays a ghost;
            // write_registry_file leaves registry_path_ untouched, so this is
            // safe from concurrent handler threads.
            write_registry_file();
        }
    }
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

void IndexServer::request_self_stop(const char* reason) {
    // Exactly once per listen: the reaper, the /shutdown trigger, and a
    // racing owner teardown may all arrive here; the callback commonly
    // exits the process, so a second delivery is a defect, not redundancy.
    bool expected = false;
    if (!self_stop_notified_.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
        return;
    }
    std::fprintf(stderr, "Index server exiting: %s\n", reason);
    running_.store(false, std::memory_order_release);
    commits_->close();
    // Stop accepting immediately: an owner that never polls is_running()
    // (the embedded MCP server) must not keep serving as a half-dead
    // zombie after deciding to exit. Full teardown still happens in the
    // owner's shutdown(). stop_listener_once() makes the pair with
    // shutdown_locked() single-shot — bare svr_.stop() is NOT idempotent
    // under a debug build (httplib asserts on the second racing call).
    stop_listener_once();
    {
        std::lock_guard lock(shutdown_mu_);
        shutdown_requested_ = true;
    }
    shutdown_cv_.notify_all();
    // Last: an owner that cannot poll is_running() (MCP-host stdio loop)
    // gets told directly. Runs after the listener stopped so the callback
    // may exit the process without leaving a half-serving socket behind.
    if (self_stop_cb_) {
        self_stop_cb_(reason);
    }
}

void IndexServer::reaper_loop() {
    // Startup eviction runs here, off the start() critical path: it pings
    // every registered peer, which is milliseconds each but unbounded in
    // count.
    evict_excess_peers();

    const std::chrono::milliseconds idle_timeout =
        idle_timeout_for_test_.value_or(
            std::chrono::seconds(config_.server.idle_timeout_sec));

    for (;;) {
        {
            std::unique_lock lock(shutdown_mu_);
            if (shutdown_cv_.wait_for(lock, reaper_tick_, [this] {
                    return shutdown_requested_ ||
                           !running_.load(std::memory_order_acquire);
                })) {
                return;
            }
        }

        if (!config_.project.root.empty()) {
            std::error_code ec;
            if (!std::filesystem::exists(config_.project.root, ec)) {
                request_self_stop("project root missing");
                return;
            }
        }

        // RSS self-cap (server.max_rss_mb): an index server must never be
        // the process that OOMs the host (the err-lookup incident: 26 GB
        // on a 2 GB corpus). The ladder is trim-then-exit, deliberately
        // NOT content-store shedding: clear() reuses FileIDs (index
        // corruption) and an emptied store silently un-searches every
        // file (candidates with no content are skipped, not reloaded) --
        // both worse than dying. Exit is already transparent here: the
        // client respawns the server on the next command, and a corpus
        // that genuinely exceeds the cap becomes a VISIBLE repeated-exit
        // config decision instead of silent degradation.
        //
        // HEADROOM after S2/D2 -- the cap now counts content, not just index
        // structures. The measure (read_own_rss_mb) is RssAnon. Since S2
        // (a9bf1ac) the content store OWNS each file's bytes as an anonymous
        // std::vector<uint8_t> (include/lci/core/file_content_store.h) plus a
        // uint32 line-offset vector -- there is no retained mmap -- so corpus
        // text lands in RssAnon in full, not as evictable page cache as it did
        // pre-D2. S2 measured the shift on the small self-repo: 172.8 -> 282.8
        // MB RssAnon, +110 MB (+63.7%), warm 3x each side; the number that
        // matters is the ratio, and it scales with corpus size.
        //
        // Arithmetic (ESTIMATE, dominant term only): content store anon ~= 1x
        // on-disk corpus text bytes (line offsets add ~4 B/line; std::vector
        // growth can hold up to ~2x capacity -- both ignored). Against the
        // shipped default cap of 4096 MB (config.h ServerConfig::max_rss_mb):
        //   50% of cap  = 2048 MB  ->  content alone at ~2 GB corpus
        //   100% of cap = 4096 MB  ->  content alone at ~4 GB corpus
        // These are CONTENT ONLY. The trigram/postings/symbol index and
        // per-request temporaries are further anonymous consumers, so the
        // real corpus that trips the cap is BELOW these figures; ~2 GB of
        // source is already halfway consumed by content before any index.
        //
        // VERDICT on the 4096 default (left UNCHANGED -- a cap change is the
        // user's decision, see criterion): after D2 the same number protects
        // against a SMALLER corpus than before, because content is now inside
        // the measured set. That is the control working as designed (content
        // growth can OOM a host exactly like index growth), not a regression
        // -- but the pre-D2 mental model ("4096 bounds the index, content is
        // evictable") is now false. If 2-4 GB corpora are expected to index
        // on memory-constrained hosts, LOWER the default so the visible
        // repeated-exit fires before the host does; a value near 2048 MB
        // makes content alone at 50% of cap the whole ceiling, which is
        // arguably too tight for index+transients. Recommend 4096 stand until
        // a real corpus is measured against it.
        if (config_.server.max_rss_mb > 0 && others_running_ == nullptr) {
            const long rss_mb = read_own_rss_mb();
            if (rss_mb > config_.server.max_rss_mb) {
                commits_->forget();
#if defined(__GLIBC__)
                malloc_trim(0);  // freed arena back to the OS first
#endif
                const long after_mb = read_own_rss_mb();
                if (after_mb > config_.server.max_rss_mb) {
                    std::fprintf(stderr,
                                 "lci-server: RSS %ld MB exceeds "
                                 "server.max_rss_mb %d MB after trim -- "
                                 "exiting rather than risking the host "
                                 "(raise the cap or shrink the corpus)\n",
                                 after_mb, config_.server.max_rss_mb);
                    request_self_stop("rss cap exceeded");
                    return;
                }
                std::fprintf(stderr,
                             "lci-server: RSS %ld -> %ld MB after trim "
                             "(cap %d MB)\n",
                             rss_mb, after_mb, config_.server.max_rss_mb);
            }
        }

        // A server whose startup build failed has nothing to serve, and it
        // never reads the project's config again: staying would keep the
        // failure after the person fixed it. It lingers only so that whoever
        // waits for the index reads the reason. An external index is its
        // owner's business.
        if (const int64_t failed_at =
                index_failed_at_ns_.load(std::memory_order_acquire);
            failed_at != 0 && owned_indexer_ != nullptr &&
            !engine_published() &&
            !indexing_active_.load(std::memory_order_acquire) &&
            steady_now_ns() - failed_at >= kFailedBuildLingerNs) {
            request_self_stop("index build failed");
            return;
        }

        // Idle exit is suppressed while indexing: a big initial index (or
        // /reindex) is work, not idleness.
        if (idle_timeout > std::chrono::milliseconds(0) &&
            !indexing_active_.load(std::memory_order_acquire)) {
            const auto idle_ns =
                steady_now_ns() -
                last_activity_ns_.load(std::memory_order_acquire);
            if (std::chrono::nanoseconds(idle_ns) >= idle_timeout) {
                request_self_stop("idle timeout reached");
                return;
            }
        }
    }
}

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
