#include <lci/indexing/watcher.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>

#include <efsw/efsw.hpp>

#include <lci/indexing/master_index.h>

namespace lci {
namespace fs = std::filesystem;

namespace {

/// Map an efsw action onto the watcher's event type.  Returns std::nullopt
/// shape via a sentinel since we want to drop unsupported actions silently.
bool map_action(efsw::Action action, FileEventType& out) {
    switch (action) {
        case efsw::Actions::Add:      out = FileEventType::Create; return true;
        case efsw::Actions::Modified: out = FileEventType::Write;  return true;
        case efsw::Actions::Delete:   out = FileEventType::Remove; return true;
        case efsw::Actions::Moved:    out = FileEventType::Rename; return true;
        default:                                                    return false;
    }
}

/// Bridge between efsw's listener interface and FileWatcher.  efsw owns the
/// listener instance via shared ownership semantics, so we keep it alive in
/// WatcherState for the duration of the watch.
class EfswBridge final : public efsw::FileWatchListener {
  public:
    explicit EfswBridge(FileWatcher* owner) : owner_(owner) {}

    void handleFileAction(efsw::WatchID /*wid*/, const std::string& dir,
                          const std::string& filename, efsw::Action action,
                          const std::string& old_filename) override {
        if (!owner_) return;
        FileEventType type{};
        if (!map_action(action, type)) return;
        owner_->on_efsw_event(dir, filename, type, old_filename);
    }

    void handleMissedFileActions(efsw::WatchID /*wid*/,
                                 const std::string& /*dir*/) override {
        if (owner_) owner_->on_events_lost();
    }

  private:
    FileWatcher* owner_;  // Non-owning; outlived by WatcherState (and thus owner)
};

/// efsw sets a static of its own, unguarded, whenever one is made, and the
/// worktrees of one process start to watch at the same time.
efsw::FileWatcher make_efsw_watcher() {
    static std::mutex mu;
    std::lock_guard lock(mu);
    return efsw::FileWatcher();
}

}  // namespace

// -- Watcher state -----------------------------------------------------------

struct FileWatcher::WatcherState {
    // Listener is constructed before watcher and destroyed after — ensures
    // efsw never dispatches into a freed bridge.  efsw::FileWatcher's dtor
    // joins its worker thread, then we drop the listener.
    EfswBridge listener;
    efsw::FileWatcher watcher;  // RAII: dtor stops worker + releases handles.
    efsw::WatchID watch_id{0};

    explicit WatcherState(FileWatcher* owner)
        : listener(owner), watcher(make_efsw_watcher()) {}
};

// -- Construction / Destruction ----------------------------------------------

FileWatcher::FileWatcher(const Config& config)
    : config_(config), rules_(std::make_shared<const FileScanner>(config)) {
    std::error_code ec;
    const fs::path resolved = fs::canonical(config.project.root, ec);
    if (!ec && resolved != fs::path(config.project.root).lexically_normal()) {
        resolved_root_ = resolved.string();
    }
}

FileWatcher::~FileWatcher() {
    stop();
}

void FileWatcher::set_callback(EventCallback cb) {
    callback_ = std::move(cb);
}

void FileWatcher::set_rescan_callback(RescanCallback cb) {
    rescan_callback_ = std::move(cb);
}

// -- Start / Stop ------------------------------------------------------------

bool FileWatcher::start(const std::string& root) {
    if (!config_.index.watch_mode) return false;
    if (root.empty()) return false;

    std::error_code ec;
    if (!fs::exists(root, ec) || ec) return false;

    std::lock_guard lock(state_mu_);
    if (!start_watching(root)) return false;
    root_ = root;
    running_.store(true, std::memory_order_release);
    return true;
}

bool FileWatcher::restart() {
    std::lock_guard lock(state_mu_);
    if (!running_.load(std::memory_order_acquire)) return true;
    state_.reset();
    if (start_watching(root_)) return true;
    running_.store(false, std::memory_order_release);
    return false;
}

bool FileWatcher::start_watching(const std::string& root) {
    state_ = std::make_unique<WatcherState>(this);

    // recursive=true so subdirectories are auto-watched as they appear.
    state_->watch_id = state_->watcher.addWatch(root, &state_->listener, true);
    if (state_->watch_id < 0) {
        // efsw returns a negative WatchID on failure (e.g. inotify exhausted,
        // bad path, permission denied).  Surface as a clean failure rather
        // than a half-initialised watcher.
        state_.reset();
        return false;
    }

    state_->watcher.watch();  // Starts the worker thread.
    return true;
}

void FileWatcher::stop() {
    std::lock_guard lock(state_mu_);
    bool was_running = running_.exchange(false, std::memory_order_acq_rel);
    if (!was_running) return;

    // Destroying state_ joins efsw's worker thread and releases all kernel
    // watch handles (inotify fds / FSEvents stream / ReadDirectoryChangesW
    // handle).  Listener outlives the worker thread because both live in the
    // same struct and the watcher member is destroyed first (declared first).
    state_.reset();
}

// -- Directory / path filtering ----------------------------------------------

// Both predicates delegate to the FileScanner a full scan uses, so an
// incremental event is admitted exactly when a rescan would index the path:
// one rule set (hidden dirs, gitignore, excludes including manifest-derived
// ones, includes, binary extensions, attributes), never a second copy.

std::shared_ptr<const FileScanner> FileWatcher::rules() const {
    std::lock_guard lock(rules_mu_);
    return rules_;
}

std::shared_ptr<const FileScanner> FileWatcher::reload_rules() {
    reloading_.store(true);
    auto fresh = std::make_shared<const FileScanner>(config_);
    {
        std::lock_guard lock(rules_mu_);
        rules_ = fresh;
    }
    reloading_.store(false);  // Only now: see is_ignore_file.
    return fresh;
}

// True for a file whose rules decide what a scan admits: a .gitignore in a
// directory the scan enters, or the repository's own exclude file.
bool FileWatcher::is_ignore_file(const std::string& path) const {
    if (!config_.index.respect_gitignore) return false;
    if (!path.ends_with(".gitignore") && !path.ends_with("exclude")) {
        return false;  // Cheap answer for nearly every event.
    }
    const std::string rel = root_relative(path);
    if (rel == ".gitignore" || rel == ".git/info/exclude") return true;
    constexpr std::string_view kName = "/.gitignore";
    if (!rel.ends_with(kName)) return false;
    // While the rules are read, the old ones may still exclude a directory
    // that the new ones admit, and its file may have been read already.
    if (reloading_.load()) return true;
    return rules()->directory_admitted(
               std::string_view(rel).substr(0, rel.size() - kName.size()));
}

std::string FileWatcher::root_relative(const std::string& path) const {
    // By its spelling, as the scan names it. fs::relative follows symlinks: a
    // file replaced by a link would be judged by the rules for its target.
    const auto spelled = fs::path(path).lexically_normal().lexically_relative(
        fs::path(config_.project.root).lexically_normal());
    if (!spelled.empty() && *spelled.begin() != "..") {
        return spelled.generic_string();
    }
    std::error_code rel_ec;
    auto rel = fs::relative(path, config_.project.root, rel_ec);
    return rel_ec ? fs::path(path).filename().generic_string()
                  : rel.generic_string();
}

bool FileWatcher::should_ignore_dir(const std::string& path) const {
    return rules()->directory_pruned(root_relative(path));
}

bool FileWatcher::admits_file(const std::string& path) const {
    return rules()->file_admitted(path, root_relative(path));
}

bool FileWatcher::holds_rules_from(const std::string& dir) const {
    return rules()->has_ignore_rules_from(root_relative(dir));
}

std::vector<std::string> FileWatcher::admitted_files_under(
    const std::string& dir, bool* ignore_file_seen) const {
    std::vector<std::string> files;
    const auto scanner = rules();
    const std::string dir_generic = fs::path(dir).generic_string();
    const std::string rel_dir = root_relative(dir);
    if (!scanner->directory_admitted(rel_dir)) return files;
    // Children's repo-relative paths are derived from the directory's by
    // string append, not fs::relative per entry (a readlink per component).
    auto rel_of = [&](const std::string& path) {
        std::string rel = rel_dir;
        rel.append(path, dir_generic.size(), std::string::npos);
        return rel;
    };
    std::error_code ec;
    fs::recursive_directory_iterator it(
        dir, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code entry_ec;
        const std::string path = it->path().generic_string();
        if (it->is_directory(entry_ec)) {
            if (entry_ec || scanner->directory_pruned(rel_of(path))) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(entry_ec) || entry_ec) continue;
        if (ignore_file_seen != nullptr && config_.index.respect_gitignore &&
            it->path().filename() == ".gitignore") {
            *ignore_file_seen = true;
        }
        const auto size = it->file_size(entry_ec);
        if (entry_ec ||
            size > static_cast<uintmax_t>(config_.index.max_file_size)) {
            continue;
        }
        if (!scanner->file_admitted(it->path(), rel_of(path))) continue;
        files.push_back(path);
    }
    std::sort(files.begin(), files.end());
    return files;
}

std::string FileWatcher::under_configured_root(std::string path) const {
    if (resolved_root_.empty() || !path.starts_with(resolved_root_)) {
        return path;
    }
    const std::string_view rest =
        std::string_view(path).substr(resolved_root_.size());
    if (rest.empty() || (rest.front() != '/' && rest.front() != '\\')) {
        return path;  // A sibling such as <root>-other, not under the root.
    }
    std::string configured = config_.project.root;
    while (configured.size() > 1 &&
           (configured.back() == '/' || configured.back() == '\\')) {
        configured.pop_back();
    }
    configured.append(rest);
    return configured;
}

// -- Event dispatch ----------------------------------------------------------

void FileWatcher::dispatch_event(const std::string& path, FileEventType type) {
    {
        std::lock_guard lock(stats_mu_);
        ++events_processed_;
        last_event_time_ = std::chrono::steady_clock::now();
    }
    if (callback_) {
        callback_(path, type);
    }
}

void FileWatcher::on_events_lost() {
    {
        std::lock_guard lock(stats_mu_);
        ++error_count_;
    }
    if (rescan_callback_) rescan_callback_(true);
}

void FileWatcher::on_efsw_event(const std::string& dir,
                                const std::string& filename,
                                FileEventType type,
                                const std::string& old_filename) {
    // A rename carries TWO facts: the old path is gone and the new one
    // exists. Dropping old_filename left the old path's index entries
    // (content, trigrams, symbols) alive forever after every rename.
    if (type == FileEventType::Rename && !old_filename.empty() &&
        old_filename != filename) {
        on_efsw_event(dir, old_filename, FileEventType::Remove);
    }

    // efsw delivers `dir` with a trailing separator on POSIX; concat is safe.
    std::string full_path;
    full_path.reserve(dir.size() + filename.size() + 1);
    full_path.append(dir);
    if (!full_path.empty() && full_path.back() != '/' &&
        full_path.back() != '\\') {
        full_path.push_back('/');
    }
    full_path.append(filename);
    full_path = under_configured_root(std::move(full_path));

    // It changes which files are indexed. The rescan reads the file itself too.
    if (is_ignore_file(full_path)) {
        if (rescan_callback_) rescan_callback_(false);
        return;
    }

    // FSEvents coalesces and does not reliably classify an unlink as a delete:
    // the event can arrive as an add or modify of a path that is already gone.
    // A file that no longer exists is removed, whatever the event called it.
    if (type == FileEventType::Create || type == FileEventType::Write) {
        std::error_code exists_ec;
        if (!fs::exists(full_path, exists_ec) && !exists_ec) {
            type = FileEventType::Remove;
        }
    }

    // While the ignore files are read, the old rules must not drop anything:
    // the plan judges the path by the new ones. Read before the rules are.
    const bool undecided = reloading_.load();

    // Filter directory events using the same exclude/gitignore rules so
    // generated/build/.git output never propagates.  efsw doesn't separate
    // dir vs file in the Add/Delete actions, so check the filesystem.
    std::error_code ec;
    bool is_dir = fs::is_directory(full_path, ec);
    if (!ec && is_dir) {
        if (!undecided && should_ignore_dir(full_path)) return;
        // A directory created or renamed into place arrives as this ONE
        // event: the kernel reports nothing for the files of a tree moved
        // in, so the pipeline indexes it from the directory. A Remove of a
        // still-present directory (efsw can deliver it early) propagates
        // too. Dispatch directly: admits_file applies FILE include
        // patterns (e.g. *.go) that a directory path would never match. A
        // Write on a directory is a metadata change with nothing to index.
        if (type != FileEventType::Write) dispatch_event(full_path, type);
        return;
    }

    if (!undecided && !admits_file(full_path)) {
        // A gone path cannot be classified as file or directory. Failing
        // the FILE rules, it may still have been a directory holding
        // indexed files (a directory rename's old name, a deleted tree), so
        // its Remove propagates unless a scan would have pruned it as a
        // directory too.
        if (type == FileEventType::Remove &&
            rules()->directory_admitted(root_relative(full_path))) {
            dispatch_event(full_path, type);
        }
        return;
    }

    // No size check here: an indexed file that grew past max_file_size has to
    // leave the index, and only the batch write knows what is indexed
    // (MasterIndex::apply_file_changes checks the size before it reads).
    dispatch_event(full_path, type);
}

// -- Stats -------------------------------------------------------------------

WatchStats FileWatcher::get_stats() const {
    std::lock_guard lock(stats_mu_);
    return WatchStats{
        .events_processed = events_processed_,
        .error_count = error_count_,
        .last_event_time = last_event_time_,
        .is_active = running_.load(std::memory_order_relaxed),
    };
}

// -- WatchPipeline -------------------------------------------------------------

WatchPipeline::WatchPipeline(const Config& config, MasterIndex& index)
    : config_(config),
      index_(index),
      watcher_(config),
      rebuilder_(std::chrono::milliseconds{config.index.watch_debounce_ms}) {
    watcher_.set_callback(
        [this](const std::string& path, FileEventType type) {
            on_event(path, type);
        });
    watcher_.set_rescan_callback(
        [this](bool events_lost) { request_rescan(events_lost); });
    rebuilder_.set_callback(
        [this](const std::vector<FileID>& file_ids) { on_rebuild(file_ids); });
}

WatchPipeline::~WatchPipeline() {
    stop();
}

bool WatchPipeline::start() {
    if (!config_.index.watch_mode) return false;
    // A fresh watch starts from a clean deletion set — every file the
    // index currently holds is alive by construction.
    deleted_.clear();
    return watcher_.start(config_.project.root);
}

void WatchPipeline::stop() {
    // Watcher first: no new events may be scheduled once the debouncer is
    // drained. DebouncedRebuilder::shutdown joins its timer thread; the
    // FileWatcher dtor (via stop) joins efsw's worker.
    watcher_.stop();
    rebuilder_.shutdown();
}

int64_t WatchPipeline::pending_event_count() {
    std::lock_guard lock(paths_mu_);
    return static_cast<int64_t>(scheduled_paths_.size() +
                                pending_paths_.size()) +
           (rescan_pending_ ? 1 : 0);
}

void WatchPipeline::on_event(const std::string& path, FileEventType type) {
    // Runs on efsw's callback thread, which must never block on an index
    // write: index_file/update_file/remove_file take bulk_mu_ and so wait
    // out a whole bulk reindex window. Only the DebouncedRebuilder's timer
    // thread ever applies writes, so every event — Remove and new-path
    // included — is queued here and reconciled in on_rebuild.
    if (type == FileEventType::Remove) {
        // Drop any pending debounced rebuild for the path — the file is
        // gone, its rebuild would read nothing.
        {
            std::lock_guard lock(paths_mu_);
            // (iterator-returning erase is not available on flat_hash_map
            // in this absl version, hence erase_if over the tiny map.)
            absl::erase_if(scheduled_paths_, [&](const auto& entry) {
                return entry.second == path;
            });
            pending_paths_.insert(path);
        }
        rebuilder_.schedule_rebuild(kPathBatchId);
        return;
    }

    const FileID fid = index_.path_to_id(path);
    if (fid == FileID{0}) {
        // New path: no FileID to debounce on, and batching by id 0 would
        // collapse distinct new files into one rebuild. Queue by path.
        {
            std::lock_guard lock(paths_mu_);
            pending_paths_.insert(path);
        }
        rebuilder_.schedule_rebuild(kPathBatchId);
        return;
    }
    {
        std::lock_guard lock(paths_mu_);
        scheduled_paths_[fid] = path;
    }
    rebuilder_.schedule_rebuild(fid);
}

void WatchPipeline::request_rescan(bool events_lost) {
    {
        std::lock_guard lock(paths_mu_);
        rescan_pending_ = true;
        events_lost_ = events_lost_ || events_lost;
    }
    rebuilder_.schedule_rebuild(kPathBatchId);
}

bool WatchPipeline::rescan_root(bool events_lost, FileChangeBatch& batch) {
    // Watch anew and put the rules in force BEFORE the scan reads anything:
    // from here on every change has an event, so whatever the scan is too
    // early to see comes with the next batch.
    if (events_lost && !watcher_.restart()) {
        std::fprintf(stderr,
                     "lci: the project folder can no longer be watched; "
                     "changes show after a reindex or a server restart\n");
    }
    const auto scanner = watcher_.reload_rules();

    // Loaded before the scan: a file a parallel build adds meanwhile is not in
    // it, and so cannot look like one the disk no longer holds.
    const auto snap = index_.load_snapshot();
    ScanResult scan = scanner->scan();
    if (!scan.error.empty()) {
        std::fprintf(stderr, "lci: %s\n", scan.error.c_str());
        return false;
    }

    absl::flat_hash_set<std::string> on_disk;
    on_disk.reserve(scan.tasks.size());
    batch = FileChangeBatch{};
    batch.indexed.reserve(scan.tasks.size());
    for (auto& task : scan.tasks) {
        on_disk.insert(task.path);
        batch.indexed.push_back(std::move(task.path));
    }
    // What could not be read (an unmounted disk, a locked folder) is not gone.
    const absl::flat_hash_set<std::string> unreadable(scan.unreadable.begin(),
                                                      scan.unreadable.end());
    const auto unknown = [&unreadable](std::string_view path) {
        if (unreadable.empty()) return false;
        for (;;) {
            if (unreadable.contains(path)) return true;
            const size_t slash = path.rfind('/');
            if (slash == std::string_view::npos || slash == 0) return false;
            path = path.substr(0, slash);
        }
    };
    for (const auto& [file, fid] : snap->file_map) {
        if (on_disk.contains(file) || unknown(file)) continue;
        deleted_.mark_deleted(fid);
        batch.removed.push_back(file);
    }
    return true;
}

// Plans one queued path against the disk and the index. Runs on the
// debouncer timer thread; nothing is written until on_rebuild applies the
// whole batch.
void WatchPipeline::plan_path(const std::string& event_path,
                              FileChangeBatch& batch,
                              DirectoryPlan& dirs) {
    // The file map's keys are generic (forward-slash) paths, and
    // plan_directories matches directories against them by prefix. A native
    // Windows event path (backslashes) matched no key there, so a renamed or
    // swapped directory's files stayed indexed on Windows.
    const std::string path = fs::path(event_path).generic_string();
    const FileID fid = index_.path_to_id(path);
    std::error_code ec;
    if (!fs::exists(path, ec) || ec) {
        // Removed (or vanished between event and rebuild).
        if (fid != FileID{0}) {
            deleted_.mark_deleted(fid);
            batch.removed.push_back(path);
        } else {
            // Not an indexed file: possibly a directory renamed away or
            // deleted as a tree, whose files get no events of their own.
            dirs.vanished.insert(path);
        }
        return;
    }
    if (fs::is_directory(path, ec) && !ec) {
        // A directory created, moved into place, or swapped in under a name
        // that held another tree, or a file, in the same debounce window.
        if (fid != FileID{0}) {
            deleted_.mark_deleted(fid);
            batch.removed.push_back(path);
        }
        dirs.present.insert(path);
        return;
    }
    if (!watcher_.admits_file(path)) {
        // The rules changed after the event was queued.
        if (fid != FileID{0}) {
            deleted_.mark_deleted(fid);
            batch.removed.push_back(path);
        }
        return;
    }
    // A directory may have stood here until a moment ago.
    if (fid == FileID{0}) dirs.vanished.insert(path);
    // A new file, or an indexed one whose bytes may have changed.
    batch.indexed.push_back(path);
}

// Folds the directory events into the batch with one pass over the file map.
// A vanished directory drops every indexed file under it. A present one is
// indexed as a scan would see it: every admitted file under it is (re)read,
// so a same-name swap replaces old bytes, and an indexed file the tree no
// longer holds is dropped instead of lingering as a ghost.
bool WatchPipeline::plan_directories(const DirectoryPlan& dirs,
                                     FileChangeBatch& batch) {
    if (dirs.vanished.empty() && dirs.present.empty()) return true;
    for (const auto* paths : {&dirs.vanished, &dirs.present}) {
        for (const auto& dir : *paths) {
            if (watcher_.holds_rules_from(dir)) return false;
        }
    }
    absl::flat_hash_set<std::string> on_disk;
    bool own_rules = false;
    for (const auto& dir : dirs.present) {
        for (auto& file : watcher_.admitted_files_under(dir, &own_rules)) {
            on_disk.insert(file);
            batch.indexed.push_back(std::move(file));
        }
        if (own_rules) return false;
    }
    const auto snap = index_.load_snapshot();
    for (const auto& [file, fid] : snap->file_map) {
        const std::string_view view(file);
        for (size_t i = view.rfind('/'); i != std::string_view::npos && i > 0;
             i = view.rfind('/', i - 1)) {
            const std::string_view dir = view.substr(0, i);
            const bool gone =
                dirs.vanished.contains(dir) ||
                (dirs.present.contains(dir) && !on_disk.contains(file));
            if (gone) {
                deleted_.mark_deleted(fid);
                batch.removed.push_back(file);
                break;
            }
        }
    }
    return true;
}

void WatchPipeline::on_rebuild(const std::vector<FileID>& file_ids) {
    // Plan against the index a bulk run publishes, not the one it replaces.
    // The pipeline starts before the startup build (IndexServer::
    // start_watch_pipeline), so a batch can fire mid-build: planned then, a
    // file deleted after the scan read it is not yet in the file map and
    // reads as a vanished directory, and its removal would be lost. Waiting
    // out the run here (bulk_mu_) plans every queued path against the
    // generation it just committed.
    index_.run_exclusive_of_index_writes([] {});

    absl::flat_hash_set<std::string> paths;
    bool rescan = false;
    bool events_lost = false;
    for (FileID fid : file_ids) {
        if (fid == kPathBatchId) {
            // Path-keyed batch: Remove and new-path events. Drain under the
            // lock, plan outside it.
            std::lock_guard lock(paths_mu_);
            paths.merge(pending_paths_);
            pending_paths_.clear();
            rescan = std::exchange(rescan_pending_, false);
            events_lost = std::exchange(events_lost_, false);
            continue;
        }

        std::lock_guard lock(paths_mu_);
        auto it = scheduled_paths_.find(fid);
        if (it == scheduled_paths_.end()) continue;
        paths.insert(std::move(it->second));
        scheduled_paths_.erase(it);
    }

    // A rescan covers every single path. If it cannot be done, they still
    // count, planned under the rules it has put in force.
    FileChangeBatch batch;
    bool rescanned = rescan && rescan_root(events_lost, batch);
    if (!rescanned) {
        DirectoryPlan dirs;
        for (const auto& path : paths) plan_path(path, batch, dirs);
        if (!plan_directories(dirs, batch) && !rescan) {
            rescanned = rescan_root(/*events_lost=*/false, batch);
        }
    }

    // Sorted and unique: a file can arrive both as its own event and from its
    // directory's scan, and the sort makes FileID assignment deterministic.
    for (auto* planned : {&batch.removed, &batch.indexed}) {
        std::sort(planned->begin(), planned->end());
        planned->erase(std::unique(planned->begin(), planned->end()), planned->end());
    }
    index_.apply_file_changes(batch);
    if (rescanned) rescans_done_.fetch_add(1, std::memory_order_release);
}

}  // namespace lci
