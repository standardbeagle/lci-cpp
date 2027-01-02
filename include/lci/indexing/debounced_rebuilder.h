#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include <lci/types.h>

namespace lci {

/// Debounces file change events and triggers a single rebuild callback.
///
/// When ScheduleRebuild is called, the rebuilder waits for the debounce
/// period with no new events before firing the callback.  Rapid saves
/// from editors collapse into a single rebuild.  A batch waits no longer than
/// `max_wait` after its first event, so a file written over and over (a log,
/// a build output) cannot hold back every other change.
class DebouncedRebuilder {
  public:
    using RebuildCallback = std::function<void(const std::vector<FileID>&)>;

    /// Creates a rebuilder with the given debounce delay (default 50ms).
    /// `max_wait` 0 means the default: 2 s, or four debounce periods if longer.
    explicit DebouncedRebuilder(
        std::chrono::milliseconds debounce = std::chrono::milliseconds{50},
        std::chrono::milliseconds max_wait = std::chrono::milliseconds{0});

    ~DebouncedRebuilder();

    DebouncedRebuilder(const DebouncedRebuilder&) = delete;
    DebouncedRebuilder& operator=(const DebouncedRebuilder&) = delete;

    /// Sets the callback invoked when the debounce period expires.
    void set_callback(RebuildCallback cb);

    /// Schedules a rebuild for the given file after the debounce period.
    void schedule_rebuild(FileID file_id);

    /// Immediately triggers a rebuild for all pending files.
    void force_rebuild();

    /// Returns the number of files pending rebuild.
    int pending_count() const;

    /// Updates the debounce delay.
    void set_debounce(std::chrono::milliseconds ms);

    /// Test instrumentation: called on the flushing thread at two steps of
    /// flush_pending, so a test can hold it there. BetweenLocks: it has its
    /// first lock and not yet the second. Gathering: it has both and has not
    /// taken the batch. Set it before any thread flushes; none by default.
    enum class FlushStep { BetweenLocks, Gathering };
    void set_flush_step_hook(std::function<void(FlushStep)> hook);

    /// Shuts down the rebuilder, cancelling any pending timer.
    void shutdown();

  private:
    void timer_thread_func();
    void flush_pending();

    RebuildCallback callback_;
    std::function<void(FlushStep)> flush_step_hook_;
    std::chrono::milliseconds debounce_;
    std::chrono::milliseconds max_wait_;

    mutable std::mutex mu_;
    /// Serializes CALLBACK INVOCATION between the timer thread and
    /// force_rebuild/flush_pending callers. Acquired BEFORE mu_, never while
    /// holding it, and held from gathering a batch to the end of its callback,
    /// so two batches can never run the callback concurrently or out of gather
    /// order. Whoever waits for a running callback therefore leaves mu_ free,
    /// and schedule_rebuild never blocks behind a rebuild. That is needed: the
    /// callback may set the watch up anew, which waits for the watch thread,
    /// and that thread may be in schedule_rebuild
    /// (models/races/flush-during-rewatch-race.kdl).
    std::mutex dispatch_mu_;
    std::condition_variable cv_;
    absl::flat_hash_set<FileID> pending_;
    std::chrono::steady_clock::time_point deadline_;
    /// When the first event of the pending batch arrived.
    std::chrono::steady_clock::time_point batch_started_;
    bool has_pending_{false};

    std::thread timer_thread_;
    bool running_{true};
};

}  // namespace lci
