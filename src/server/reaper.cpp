#include <lci/server/server.h>

#include <chrono>
#include <cstdio>
#include <filesystem>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include <lci/core/portable.h>

#include "commit_indexes.h"
#include "server_internal.h"

namespace lci {

// -- Lifecycle reaper ---------------------------------------------------------

namespace {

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

// Registry-file mtime is the cross-process LRU key for eviction; refreshing
// it on every request would be an fs write per request, so throttle.
constexpr int64_t kRegistryTouchIntervalNs = 60'000'000'000;  // 60s
// How long a server outlives its failed startup build. Clients that wait for
// the index poll /status every 100 ms.
constexpr int64_t kFailedBuildLingerNs = 5'000'000'000;  // 5s

}  // namespace

long own_memory_mb(int cap_mb) {
#if defined(__GLIBC__)
    if (read_own_rss_mb() > cap_mb) malloc_trim(0);
#else
    (void)cap_mb;
#endif
    return read_own_rss_mb();
}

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

}  // namespace lci
