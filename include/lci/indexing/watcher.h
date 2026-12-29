#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <lci/config.h>
#include <lci/indexing/pipeline_scanner.h>
#include <lci/indexing/debounced_rebuilder.h>
#include <lci/indexing/deleted_file_tracker.h>
#include <lci/indexing/pipeline_scanner.h>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

namespace lci {

class MasterIndex;
struct FileChangeBatch;

/// Type of file system event detected by the watcher.
enum class FileEventType : uint8_t {
    Create = 0,
    Write,
    Remove,
    Rename,
};

/// Statistics for file watching operations.
struct WatchStats {
    int64_t events_processed{};
    int64_t error_count{};
    std::chrono::steady_clock::time_point last_event_time{};
    bool is_active{};
};

/// Cross-platform file watcher backed by efsw (Linux inotify, macOS FSEvents,
/// Windows ReadDirectoryChangesW).
///
/// Replaces the prior hand-rolled per-platform implementation that leaked
/// inotify watch descriptors on abnormal shutdown.  efsw RAII-owns its
/// platform handles, so destruction releases all kernel resources.
///
/// Thread safety: Start/Stop are not concurrent-safe with each other.
/// Callbacks may be invoked from efsw's internal worker thread.
class FileWatcher {
  public:
    using EventCallback = std::function<void(const std::string& path,
                                             FileEventType event)>;

    explicit FileWatcher(const Config& config);
    ~FileWatcher();

    FileWatcher(const FileWatcher&) = delete;
    FileWatcher& operator=(const FileWatcher&) = delete;

    /// Sets the callback invoked for each filtered file event.
    void set_callback(EventCallback cb);

    /// Sets the callback invoked when single events are not enough and the
    /// whole root has to be compared with the index: the system lost events
    /// (`events_lost`), or an ignore file changed.
    using RescanCallback = std::function<void(bool events_lost)>;
    void set_rescan_callback(RescanCallback cb);

    /// Starts watching the given root directory recursively.
    /// Returns false if watch mode is disabled or the root is invalid.
    bool start(const std::string& root);

    /// Stops the watcher and releases all kernel watch handles.
    void stop();

    /// Drops the watch and sets it up anew, so that directories whose
    /// creation was lost are watched too. Changes made meanwhile have no
    /// events: scan AFTER this returns. False when the root can no longer be
    /// watched; no-op (true) once stopped.
    bool restart();

    /// Reads the ignore files again and puts the new rules in force. Returns
    /// them: scan with these AFTER this returns, since an event that the old
    /// rules dropped is seen by nobody else.
    std::shared_ptr<const FileScanner> reload_rules();

    /// True when a scan with the rules now in force would index the file.
    /// An event waits in a batch, and the rules can change meanwhile.
    bool admits_file(const std::string& path) const;

    /// True when the rules in force hold some from a .gitignore in `dir` or
    /// below it: they go when the directory goes.
    bool holds_rules_from(const std::string& dir) const;

    /// Returns current watch statistics.
    WatchStats get_stats() const;

    /// Every file under the existing directory `dir` that a full scan
    /// would index, sorted: pruned subdirectories are not entered and each
    /// file passes the scanner's file rules and the size cap. Empty when
    /// the scan would not descend into `dir` at all. A tree moved or
    /// renamed into place arrives as one directory event with no per-file
    /// events, so this is how the pipeline indexes it.
    /// `ignore_file_seen` is set when the tree brings a .gitignore of its
    /// own, whose rules the current ones do not hold.
    std::vector<std::string> admitted_files_under(
        const std::string& dir, bool* ignore_file_seen = nullptr) const;

    // -- Internal: invoked by the efsw listener adapter.  Public so the
    // -- adapter (defined in the .cpp) can dispatch without friend coupling.
    /// `old_filename` is non-empty only for Rename events: efsw's previous
    /// name for the entry. The watcher then emits a Remove for the old path
    /// before the Rename for the new one.
    void on_efsw_event(const std::string& dir, const std::string& filename,
                       FileEventType type,
                       const std::string& old_filename = std::string());
    /// The system lost events (queue or buffer overflow).
    void on_events_lost();

  private:
    bool start_watching(const std::string& root);
    std::shared_ptr<const FileScanner> rules() const;
    bool is_ignore_file(const std::string& path) const;
    bool should_ignore_dir(const std::string& path) const;
    std::string root_relative(const std::string& path) const;
    void dispatch_event(const std::string& path, FileEventType type);
    std::string under_configured_root(std::string path) const;

    const Config& config_;
    // Replaced as a whole when an ignore file changes; readers take a copy of
    // the pointer.
    mutable std::mutex rules_mu_;
    std::shared_ptr<const FileScanner> rules_;
    // Up while the ignore files are read: the old rules cannot say then which
    // of them count.
    std::atomic<bool> reloading_{false};
    // project.root with symlinks resolved, set only when that differs from
    // project.root. FSEvents reports resolved paths (/private/var/... for
    // /var/...) while the index keys files under project.root.
    std::string resolved_root_;
    EventCallback callback_;
    RescanCallback rescan_callback_;

    // Forward-declared platform/efsw state — defined in the .cpp to avoid
    // leaking efsw headers into the include tree.
    struct WatcherState;
    // Guards state_: restart() runs on the rebuild thread, stop() on another.
    // Never taken on efsw's thread, which both of them join.
    std::mutex state_mu_;
    std::string root_;
    std::unique_ptr<WatcherState> state_;
    std::atomic<bool> running_{false};

    // Stats (mutable for const get_stats)
    mutable std::mutex stats_mu_;
    int64_t events_processed_{};
    int64_t error_count_{};
    std::chrono::steady_clock::time_point last_event_time_{};
};

/// What a live watch path reports about itself.
struct WatchStatus {
    int64_t pending_events{};
};

/// Reads the watch path of whoever serves the index; empty while none runs.
using WatchStatusSource = std::function<std::optional<WatchStatus>()>;

/// Wires the watch path end to end: FileWatcher events on the project root
/// are debounced and applied to a MasterIndex as incremental
/// index_file/update_file/remove_file writes, so a running server serves
/// fresh results without a manual /reindex.
///
/// Event policy (all writes run on the DebouncedRebuilder's timer thread —
/// the efsw callback thread never touches the index, because the
/// single-file write APIs acquire MasterIndex::bulk_mu_ and would block on
/// a bulk reindex window for minutes, overflowing the inotify queue):
///   - Remove: the path is queued in pending_paths_ (batched under
///     kPathBatchId); at rebuild time the file id is recorded in a
///     DeletedFileTracker snapshot and the file removed from the index. A
///     gone path that is not an indexed file may have been a directory
///     (renamed away, or deleted as a tree, which delivers no per-file
///     events): every indexed file under it is removed the same way.
///   - Create/Write/Rename of a NOT-yet-indexed path: queued in
///     pending_paths_, then applied via index_file (a new path has no
///     FileID to debounce on). A directory is applied by indexing every
///     not-yet-indexed file FileWatcher::admitted_files_under returns.
///   - Write/Rename of an indexed path: debounced per FileID, then applied
///     via update_file with content read from disk.
///
/// Mutual exclusion with a bulk reindex is structural: on_rebuild waits out
/// a running bulk window before it plans (MasterIndex::
/// run_exclusive_of_index_writes), and the batch write itself acquires
/// bulk_mu_ (see the INVARIANT in master_index.cpp), so rebuilds are
/// applied, never rescheduled or dropped. The server starts the pipeline
/// before its startup build, so events during that build are queued and
/// applied once it has published.
///
/// Lost events and ignore files: when the system drops events, or a
/// .gitignore changes, the next batch compares the whole root with the index
/// (rescan_root) instead of single paths. The order is fixed: watch anew, put
/// the rules in force, then scan. A change after the scan read a file has an
/// event of its own then (models/races/lost-events-race.kdl).
///
/// Exclude/gitignore rules from the Config (.lci.kdl) are enforced by the
/// FileWatcher itself before any event reaches this pipeline.
class WatchPipeline {
  public:
    WatchPipeline(const Config& config, MasterIndex& index);
    ~WatchPipeline();

    WatchPipeline(const WatchPipeline&) = delete;
    WatchPipeline& operator=(const WatchPipeline&) = delete;

    /// Starts watching config.project.root. Returns false when watch_mode
    /// is disabled or the root is invalid (same contract as
    /// FileWatcher::start).
    bool start();

    /// Stops the watcher and drains the debouncer. Idempotent.
    void stop();

    /// Compares the whole root with the index in the next batch. The watcher
    /// asks for it; `events_lost` also sets the watch up anew.
    void request_rescan(bool events_lost);

    /// How many rescans are done and in the index.
    int64_t rescans_done() const {
        return rescans_done_.load(std::memory_order_acquire);
    }

    /// Files deleted since start (lock-free read snapshot).
    const DeletedFileTracker& deleted_files() const { return deleted_; }

    /// Files and paths queued for a batch that has not taken them yet; a
    /// requested rescan counts as one.
    int64_t pending_event_count();

  private:
    /// Sentinel FileID scheduling a drain of pending_paths_: Remove and
    /// new-path events have no (stable) FileID to debounce on, so they
    /// share one batch slot. Real FileIDs start at 1.
    static constexpr FileID kPathBatchId{0};

    void on_event(const std::string& path, FileEventType type);
    /// Plans every difference between the disk and the index, as a full scan
    /// sees the disk. False when the root could not be scanned: the index
    /// stays as it is.
    bool rescan_root(bool events_lost, FileChangeBatch& batch);
    /// Plans the batch's paths and applies them as ONE
    /// MasterIndex::apply_file_changes write. Runs on the debouncer timer
    /// thread; may block on MasterIndex::bulk_mu_.
    void on_rebuild(const std::vector<FileID>& file_ids);
    /// Directory paths a batch saw: gone from disk (`vanished`) or present
    /// without being an indexed file (`present`: created, moved in, swapped).
    struct DirectoryPlan {
        absl::flat_hash_set<std::string> vanished;
        absl::flat_hash_set<std::string> present;
    };
    /// Plans one queued path against disk and index: a removal, a file to
    /// (re)index, or a directory for plan_directories.
    void plan_path(const std::string& path, FileChangeBatch& batch,
                   DirectoryPlan& dirs);
    /// Folds the directory paths into the batch in one pass over the file map.
    /// False when a directory brings ignore rules, or takes some with it:
    /// rescan instead.
    bool plan_directories(const DirectoryPlan& dirs,
                          FileChangeBatch& batch);

    const Config& config_;
    MasterIndex& index_;
    FileWatcher watcher_;
    DebouncedRebuilder rebuilder_;
    DeletedFileTracker deleted_;

    // Debounce batch -> path resolution. The DebouncedRebuilder keys on
    // FileID; the path is needed to reload content when the batch fires.
    std::mutex paths_mu_;
    absl::flat_hash_map<FileID, std::string> scheduled_paths_;
    /// Paths queued without a FileID (Remove events, not-yet-indexed
    /// paths), drained when the kPathBatchId batch fires.
    absl::flat_hash_set<std::string> pending_paths_;
    bool rescan_pending_{false};
    bool events_lost_{false};
    std::atomic<int64_t> rescans_done_{0};
};

}  // namespace lci
