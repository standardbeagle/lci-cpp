#include <lci/indexing/master_index.h>

#include <lci/analysis/side_effect_analyzer.h>
#include <lci/core/line_endings.h>
#include <lci/language_map.h>

#include <absl/container/flat_hash_set.h>

#if defined(__linux__)
#include <malloc.h>  // defines __GLIBC__ for the malloc_trim guard below
#endif

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string_view>
#include <thread>

namespace lci {
namespace {

/// Runs `f` on scope exit. Used to release the bulk indexing window and
/// the is_indexing_ flag on every path out of index_directory(),
/// exceptions included.
template <class F>
class ScopeExit {
  public:
    explicit ScopeExit(F f) : f_(std::move(f)) {}
    ~ScopeExit() { f_(); }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

  private:
    F f_;
};

template <class F>
ScopeExit<F> make_scope_exit(F f) {
    return ScopeExit<F>(std::move(f));
}

}  // namespace


namespace {
/// Same cap policy as the pipeline worker (pipeline_processor.cpp);
/// see postings_token_cap for the ceiling rationale.
size_t data_cap(const Config& cfg, std::string_view path,
                std::string_view content) {
    return postings_token_cap(language_info_for_path(path).is_code,
                              has_high_entropy_section(content),
                              cfg.index.data_file_token_cap);
}

// The attribute set this index classifies against: the ruleset lci ships
// with, extended by the project's `attributes` block. A malformed block is
// reported by the config loader; here it degrades to the shipped set rather
// than leaving the index with no attributes at all.
PathAttrRegistry build_attr_registry(const Config& config) {
    std::string error;
    return PathAttrRegistry::with_config(config.attribute_defs,
                                         config.attributes, error);
}

}  // namespace


// -- Construction / Destruction -----------------------------------------------

MasterIndex::MasterIndex(const Config& config)
    : config_(config),
      attr_registry_(build_attr_registry(config)),
      path_classifier_(attr_registry_),
      ref_tracker_(&symbol_location_index_),
      file_content_store_(std::make_shared<FileContentStore>(
          static_cast<int64_t>(config.performance.max_memory_mb) * 1024 * 1024)),
      file_service_(std::make_shared<FileService>(
          file_content_store_, config.index.max_file_size)) {
#ifdef _WIN32
    // Every stored file path is GENERIC (forward-slash: the scanner keys
    // file_map by entry.path().generic_string()), and
    // relative_to_project_root prefix-strips the root against those keys. A
    // native backslash root (std::filesystem::path::string()) never
    // matches, so every attribute rule and root-relative emission silently
    // misclassified on Windows. Normalize the root once, up front.
    std::replace(config_.project.root.begin(), config_.project.root.end(),
                 '\\', '/');
#endif
    // Reference resolution reads the same attribute set the classifier does,
    // so a project's `.lci.kdl` attributes reach the low-quality gate.
    ref_tracker_.set_attr_registry(&attr_registry_);
    snapshot_.store(std::make_shared<const FileSnapshot>());
}

MasterIndex::~MasterIndex() {
    clear();
}

// -- Lock-free snapshot -------------------------------------------------------

std::shared_ptr<const FileSnapshot> MasterIndex::load_snapshot() const {
    return snapshot_.load(std::memory_order_acquire);
}

FileID MasterIndex::path_to_id(const std::string& path) const {
    auto snap = load_snapshot();
    auto it = snap->file_map.find(path);
#ifdef _WIN32
    // file_map keys are generic (forward-slash) paths — the scanner stores
    // entry.path().generic_string(). Callers routinely hold native
    // backslash spellings (std::filesystem::path::string()), so retry with
    // separators normalized before reporting a miss.
    if (it == snap->file_map.end() &&
        path.find('\\') != std::string::npos) {
        std::string generic = path;
        std::replace(generic.begin(), generic.end(), '\\', '/');
        it = snap->file_map.find(generic);
    }
#endif
    return it != snap->file_map.end() ? it->second : FileID{0};
}

std::string_view MasterIndex::id_to_path(const FileSnapshot& snap,
                                         FileID file_id) const {
    auto it = snap.reverse_file_map.find(file_id);
    if (it == snap.reverse_file_map.end()) return {};
    return it->second;
}

std::string MasterIndex::id_to_path(FileID file_id) const {
    auto snap = load_snapshot();
    return std::string(id_to_path(*snap, file_id));
}

std::string MasterIndex::reload_evicted_content(const FileSnapshot& snap,
                                                FileID file_id) const {
    if (!of_the_disk_) return {};
    std::string_view path_view = id_to_path(snap, file_id);
    if (path_view.empty()) return {};
    const std::string path(path_view);
    // The scanner's admission and size rules hold for a reload too: a path
    // indexed as a regular file can since have become a symlink (a branch
    // checkout swaps it) or grown past max_file_size, and an unguarded read
    // served the link target's bytes or buffered the whole file per search.
    if (!path_admissible_for_index(path, config_.project.root,
                                   config_.index.follow_symlinks)) {
        return {};
    }
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || static_cast<int64_t>(size) > config_.index.max_file_size) {
        return {};
    }
    std::ifstream in{path, std::ios::binary};
    if (!in) return {};
    std::string bytes((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
    if (!in.good() && !in.eof()) return {};
    return bytes;
}

// -- Commits -------------------------------------------------------------------

// Brackets one commit's publishes for read_one_generation. The end runs on
// unwind too: a commit that throws mid-publish must not leave publish_seq_
// odd, or every reader would wait forever.
class MasterIndex::CommitBracket {
  public:
    explicit CommitBracket(MasterIndex& index) : index_(index) {
        index_.begin_commit();
    }
    ~CommitBracket() { index_.end_commit(); }
    CommitBracket(const CommitBracket&) = delete;
    CommitBracket& operator=(const CommitBracket&) = delete;

  private:
    MasterIndex& index_;
};

void MasterIndex::prune_retired_content() {
    if (retired_content_ids_.empty()) return;
    absl::flat_hash_set<FileID> drop(retired_content_ids_.begin(),
                                     retired_content_ids_.end());
    retired_content_ids_.clear();
    file_content_store_->erase_ids(drop);
}

// Publishes an incremental write staged under set_write_staging(true): the
// sub-indexes and the file snapshot as one commit, then frees the content
// the write retired.
void MasterIndex::commit_staged_write(std::shared_ptr<FileSnapshot> work) {
    {
        CommitBracket commit(*this);
        set_write_staging(false);
        if (work) publish_snapshot(std::move(work));
    }
    prune_retired_content();
}

void MasterIndex::retire_content(FileID id) {
    if (id != FileID{0}) retired_content_ids_.push_back(id);
}

// An incremental write's staging window: opened on construction; commit()
// publishes it as one generation. A write that throws before commit()
// closes the windows without publishing the file snapshot, so a
// half-written file stays invisible, and its retired content stays (the
// published generation may still refer to it). The index then says that it is
// incomplete, until the next full build.
class MasterIndex::StagedWrite {
  public:
    explicit StagedWrite(MasterIndex& index) : index_(&index) {
        index_->set_write_staging(true);
    }
    ~StagedWrite() {
        if (index_ != nullptr) {
            if (std::uncaught_exceptions() > 0) {
                index_->incomplete_.store(true, std::memory_order_release);
            }
            index_->set_write_staging(false);
            index_->retired_content_ids_.clear();
        }
    }
    void commit(std::shared_ptr<FileSnapshot> work) {
        // Searches wait while a commit is open, and it must not throw.
        index_->postings_index_.fold_staged();
        MasterIndex* index = index_;
        index_ = nullptr;
        index->commit_staged_write(std::move(work));
    }
    StagedWrite(const StagedWrite&) = delete;
    StagedWrite& operator=(const StagedWrite&) = delete;

  private:
    MasterIndex* index_;
};

// -- Bulk indexing mode toggle ------------------------------------------------

void MasterIndex::set_bulk_indexing(bool enabled) {
    trigram_index_.set_bulk_indexing(enabled);
    // Opens/closes the ReferenceTracker bulk RCU window (staging snapshot +
    // single publish on close), avoiding O(files^2) per-file snapshot clones.
    ref_tracker_.set_bulk_indexing(enabled);
    symbol_location_index_.set_bulk_indexing(enabled);
    postings_index_.set_bulk_indexing(enabled);
}

void MasterIndex::set_write_staging(bool enabled) {
    // The sub-indexes' staging windows alone. The reference tracker gets
    // set_staged_writes, not set_bulk_indexing: bulk mode also makes its
    // resolve pass rebuild the import graph from the queued files only,
    // which would drop every other file's imports in an incremental batch.
    trigram_index_.set_bulk_indexing(enabled);
    ref_tracker_.set_staged_writes(enabled);
    symbol_location_index_.set_bulk_indexing(enabled);
    postings_index_.set_bulk_indexing(enabled);
}

void MasterIndex::run_exclusive_of_index_writes(
    const std::function<void()>& fn) {
    std::lock_guard<std::mutex> bulk_lock(bulk_mu_);
    fn();
}

// -- Directory indexing -------------------------------------------------------

std::string MasterIndex::build_error() const {
    std::lock_guard<std::mutex> lock(build_error_mu_);
    return build_error_;
}

bool MasterIndex::build_failed(std::string reason) {
    std::fprintf(stderr, "lci: %s\n", reason.c_str());
    std::lock_guard<std::mutex> lock(build_error_mu_);
    build_error_ = std::move(reason);
    return false;
}

bool MasterIndex::index_directory(const std::string& root,
                                  MasterIndex* sibling) {
    std::lock_guard<std::mutex> bulk_lock(bulk_mu_);

    // Clear-and-claim under stop_mu_: a concurrent `request_stop()` either
    // runs entirely before this block (its stale flag is overwritten —
    // intended, no run was in flight) or entirely after (it observes
    // is_indexing_=1 and either forwards into the now-published pipeline
    // or sets stop_requested_=true for the second-stage check below).
    {
        std::lock_guard<std::mutex> stop_lock(stop_mu_);
        int32_t expected = 0;
        if (!is_indexing_.compare_exchange_strong(expected, 1)) {
            return build_failed("another index build is running");
        }
        stop_requested_.store(false, std::memory_order_release);
    }

    auto start = std::chrono::steady_clock::now();

    // Unwind guard. Anything that escapes this body -- a throwing
    // directory_iterator in the scanner, a generated-artifact probe, a
    // bad_alloc mid-parse -- must still close the bulk window and release
    // is_indexing_. Without it a single throw latched is_indexing_=1 and
    // every later reindex returned false for the life of the process.
    bool bulk_window_open = false;
    bool side_effect_staging_open = false;
    bool writing_generation = false;
    auto unwind = make_scope_exit([&] {
        // Before the window closes: that publishes the half-written staging.
        if (writing_generation) {
            incomplete_.store(true, std::memory_order_release);
        }
        if (side_effect_staging_open && side_effect_sink_) {
            side_effect_sink_->abort_staging();
        }
        if (bulk_window_open) set_bulk_indexing(false);
        {
            std::lock_guard<std::mutex> stop_lock(stop_mu_);
            committing_.reset();
        }
        is_indexing_.store(0, std::memory_order_release);
    });

    // After the claim, which forgets a stop meant for the run before: a caller
    // would take this failure for that stop.
    if (root.empty()) return build_failed("no directory to index");
    if (!std::filesystem::exists(root)) {
        return build_failed("the directory to index does not exist: " + root);
    }

    const auto as_on_the_disk =
        [this](std::shared_ptr<FileSnapshot>& work) -> std::optional<size_t> {
        const auto changes = changes_from(*work);
        // One file at a time is slower than a build from scratch when there
        // are many of them.
        if (!changes || stop_requested() ||
            (changes->indexed.size() + changes->removed.size()) * 10 >
                work->file_map.size()) {
            return std::nullopt;
        }
        bool parsed = false;
        // What cannot be read here would stay with the sibling's text.
        return apply_file_changes_locked(*changes, Unreadable::Remove, work,
                                         parsed);
    };
    if (sibling != nullptr && index_from(*sibling, as_on_the_disk)) {
        indexing_time_ns_.store(
            std::chrono::nanoseconds(std::chrono::steady_clock::now() - start)
                .count(),
            std::memory_order_release);
        return true;
    }
    if (stop_requested()) {
        return build_failed("index cancelled before the scan");
    }

    // Open the bulk window BEFORE touching any sub-index. Each sub-index
    // takes a private staging copy of its current generation and publishes
    // nothing until the window closes, so every read during this run keeps
    // answering from the previously published generation. The old order --
    // clear() first, window second -- published four empty snapshots up
    // front, which is why the live server answered "symbol not found" for
    // the whole duration of a reindex.
    //
    // The file content store is not staged: the scan loads bytes into it as
    // it reads them. Queries against the still-published old snapshot
    // resolve FileIDs through it, so an unchanged file keeps its id and a
    // changed one is loaded under a NEW id (FileContentStore::add_file); the
    // old id keeps the bytes the old generation was built from for the
    // whole run. Prior-generation-only entries are pruned after the new
    // snapshot is published -- see retain_only below.
    set_bulk_indexing(true);
    bulk_window_open = true;

    // Run the pipeline.
    Pipeline pipeline(config_, file_service_,
                      &trigram_index_, &ref_tracker_, &postings_index_);
    pipeline.set_side_effect_target(side_effect_sink_);

    // Freeze the side-effect results readers see for the whole run and
    // redirect the workers' merges into a private staging map. Readers keep
    // answering from the pre-run generation until the commit path publishes
    // (or a cancel restores it), so they never observe a torn rehash.
    if (side_effect_sink_) {
        side_effect_sink_->begin_staging();
        side_effect_staging_open = true;
    }

    // Wire the integrator with auxiliary indexes so symbol-aware paths
    // (import resolution, symbol location index) are populated as
    // ProcessedFile results stream through. Without this, `merge_symbols`
    // skips imports and the symbol location index stays empty.
    pipeline.integrator().set_file_content_store(file_content_store_.get());
    pipeline.integrator().set_symbol_location_index(&symbol_location_index_);

    // Publish the active pipeline so `request_stop()` can forward into
    // it from another thread. Re-check stop_requested_ under the lock
    // to avoid losing a stop request that arrived between the CAS above
    // and the pipeline construction.
    {
        std::lock_guard<std::mutex> stop_lock(stop_mu_);
        active_pipeline_ = &pipeline;
        if (stop_requested_.load(std::memory_order_acquire)) {
            pipeline.request_stop();
        }
    }

    // Also when the scan throws: a later request_stop() must not find the
    // pipeline of a run that is over.
    auto withdraw_pipeline = make_scope_exit([&] {
        std::lock_guard<std::mutex> stop_lock(stop_mu_);
        active_pipeline_ = nullptr;
    });
    if (build_step_hook_) build_step_hook_(BuildStep::Scanning);

    // Scan + parse only: buffers ProcessedFile results, writes nothing
    // into the indexes. Integration is a separate step below, reached
    // only once the run is known to commit.
    pipeline.scan_and_parse();

    {
        const auto parsed = pipeline.get_progress();
        std::lock_guard<std::mutex> stop_lock(stop_mu_);
        active_pipeline_ = nullptr;
        committing_ = IndexingProgressSnapshot{
            IndexingPhase::Merging, parsed.files_processed, parsed.total_files,
            100, parsed.elapsed.count()};
        committing_since_ = std::chrono::steady_clock::now();
    }

    if (post_parse_hook_) post_parse_hook_();

    if (!pipeline.scan_error().empty()) {
        // Reject overflow policy: fail the run with the scanner's message
        // rather than publishing an empty index that looks like success.
        // The guard closes the window, republishing the untouched clone of
        // the prior generation.
        return build_failed(pipeline.scan_error());
    }

    if (stop_requested()) {
        // Cancellation is a failure, not a shorter success. The buffered
        // partial parse is discarded and nothing is cleared, so the
        // previously published generation survives the run intact and the
        // caller can tell a cancelled reindex from a complete one.
        return build_failed(
            "index cancelled; keeping the previous index generation");
    }

    // -- Commit path ---------------------------------------------------------
    // Past this point the run is known to succeed. Clearing here only
    // empties the unpublished staging snapshots; readers still see the old
    // generation until the window closes below. Should something throw all the
    // same (out of memory), the unwind guard marks the index incomplete and
    // publishes what there is.
    writing_generation = true;
    trigram_index_.clear();
    ref_tracker_.clear();
    postings_index_.clear();
    symbol_location_index_.clear();

    pipeline.integrate();
    if (build_step_hook_) build_step_hook_(BuildStep::Committing);

    // The run committed: publish the staged side-effect generation with one
    // atomic swap. A reader that was mid-iteration over the pre-run
    // generation keeps that snapshot pinned and is unaffected.
    if (side_effect_staging_open && side_effect_sink_) {
        side_effect_sink_->commit_staging();
        side_effect_staging_open = false;
        side_effects_missing_ = false;
    }

    // Publish the symbol-location index now: the pipeline has fully populated
    // it, and process_all_references reads it (find_symbol_id_at_position) to
    // resolve reference sources/targets. Under the bulk window those writes sat
    // in the staging snapshot, invisible to the lock-free reader; close the
    // window here so resolution sees the committed data. (No further
    // index_file_symbols runs in this pass; the redundant close at
    // set_bulk_indexing(false) below is a no-op.)
    symbol_location_index_.set_bulk_indexing(false);

    // Post-pipeline: resolve cross-file references.
    ref_tracker_.process_all_references();

    // Build the file snapshot from the integrator's file map.
    auto& integrator = pipeline.integrator();
    auto& progress_tracker = pipeline.progress_tracker();
    auto new_snapshot = std::make_shared<FileSnapshot>();

    int integrated = progress_tracker.integrated_count();

    // Copy the integrator's own map rather than probing FileIDs 1..N. Files
    // that load and then fail (binary magic, parse bail) consume an id without
    // ever entering the map, so assigned ids run ahead of any count derived
    // from integrated files — and every survivor holding an id past that bound
    // used to disappear from the published snapshot.
    const auto& integrated_files = integrator.file_map();
    new_snapshot->file_map.reserve(integrated_files.size());
    new_snapshot->reverse_file_map.reserve(integrated_files.size());
    for (const auto& [path, fid] : integrated_files) {
        new_snapshot->file_map[path] = fid;
        new_snapshot->reverse_file_map[fid] = path;
        PathAttrId attr = classify_file_attr(path, fid);
        if (attr != kFallbackAttr) {
            new_snapshot->file_attrs[fid] = attr;
        }
    }

    postings_index_.fold_staged();

    auto progress = pipeline.get_progress();
    // INVARIANT (enforced): a bulk reindex never runs concurrently with the
    // incremental writers. index_file/update_file/remove_file acquire
    // bulk_mu_ BEFORE snapshot_mu_, so an incremental write waits out this
    // whole clear->publish span instead of landing in the sub-index staging
    // generations, where the clear()s above would silently clobber it and
    // diverge state across indexes. Lock order is bulk_mu_ -> snapshot_mu_
    // everywhere; no path takes snapshot_mu_ and then bulk_mu_.
    //
    // The file snapshot and the staged sub-indexes publish as one commit
    // (read_one_generation): a search sees the old generation or the new
    // one, never the new file map over the old trigrams.
    {
        CommitBracket commit(*this);
        publish_snapshot(std::move(new_snapshot));
        set_bulk_indexing(false);
        bulk_window_open = false;
    }
    writing_generation = false;
    incomplete_.store(false, std::memory_order_release);

    // New generation is live: drop content entries that did not survive it
    // (deleted files, the old bytes of changed files, load/binary failures,
    // and — on the very first build — nothing). Changed files were loaded
    // under new ids (FileContentStore::add_file), so until this point a
    // reader of the old generation still resolves every old id to the bytes
    // it was indexed from.
    {
        absl::flat_hash_set<FileID> keep;
        keep.reserve(integrated_files.size());
        for (const auto& [path_unused, fid] : integrated_files) keep.insert(fid);
        file_content_store_->retain_only(keep);
    }

    processed_files_.store(static_cast<int64_t>(integrated),
                           std::memory_order_release);
    total_files_.store(static_cast<int64_t>(progress.total_files),
                       std::memory_order_release);

#if defined(__GLIBC__)
    // Return freed arena to the OS. The parse stage's transient peak
    // (tree-sitter trees, worker scratch) leaves large freed-but-retained
    // arena behind -- RSS a long-running server carries forever without
    // this. glibc releases only whole free trailing/interior regions, so
    // live index structures are untouched; one syscall-bounded call at
    // the end of a bulk build, never on a query path.
    malloc_trim(0);
#endif

    auto elapsed = std::chrono::steady_clock::now() - start;
    indexing_time_ns_.store(
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count(),
        std::memory_order_release);

    // is_indexing_ is released by the unwind guard.
    return true;
}

void MasterIndex::record_missing_side_effects() {
    std::lock_guard<std::mutex> bulk_lock(bulk_mu_);
    if (!side_effects_missing_ || side_effect_sink_ == nullptr) return;
    Pipeline pipeline(config_, file_service_, nullptr, nullptr, nullptr);
    pipeline.set_side_effect_target(side_effect_sink_);
    {
        std::lock_guard<std::mutex> stop_lock(stop_mu_);
        if (stop_requested()) return;
        active_pipeline_ = &pipeline;
    }
    side_effect_sink_->begin_staging();
    auto unwind = make_scope_exit([&] {
        {
            std::lock_guard<std::mutex> stop_lock(stop_mu_);
            active_pipeline_ = nullptr;
        }
        if (side_effects_missing_) side_effect_sink_->abort_staging();
    });
    pipeline.scan_and_parse();
    if (stop_requested()) return;
    side_effect_sink_->commit_staging();
    side_effects_missing_ = false;
}

void MasterIndex::set_post_parse_hook(std::function<void()> hook) {
    post_parse_hook_ = std::move(hook);
}

void MasterIndex::set_build_step_hook(std::function<void(BuildStep)> hook) {
    build_step_hook_ = std::move(hook);
}

void MasterIndex::request_stop() {
    // Set the persistent flag first so an `index_directory` call that
    // hasn't yet published its pipeline pointer still observes the stop
    // request when it acquires `stop_mu_`.
    stop_requested_.store(true, std::memory_order_release);

    std::lock_guard<std::mutex> stop_lock(stop_mu_);
    if (active_pipeline_ != nullptr) {
        active_pipeline_->request_stop();
    }
}

void MasterIndex::forget_stop() {
    stop_requested_.store(false, std::memory_order_release);
}

bool MasterIndex::has_active_pipeline() const {
    std::lock_guard<std::mutex> stop_lock(stop_mu_);
    return active_pipeline_ != nullptr;
}

bool MasterIndex::stop_requested() const {
    return stop_requested_.load(std::memory_order_acquire);
}

MasterIndex::IndexingProgressSnapshot MasterIndex::get_progress() const {
    IndexingProgressSnapshot snap{};

    // Fast path: no active run -> idle, zero counters. We check
    // is_indexing_ first to avoid a needless mutex acquisition on the
    // common /status read path. The active_pipeline_ pointer is only
    // valid while is_indexing_ is set, but we still take stop_mu_ before
    // dereferencing it: a racing index_directory() return clears
    // is_indexing_ and the pipeline pointer, and the lock provides the
    // happens-before edge guaranteeing we see a consistent state.
    if (is_indexing_.load(std::memory_order_acquire) == 0) {
        return snap;
    }

    std::lock_guard<std::mutex> lock(stop_mu_);
    if (active_pipeline_ == nullptr) {
        // Parsed and not yet published. Otherwise the run has no pipeline
        // yet, or finished between the is_indexing_ check and the lock: idle.
        // Never a stale tracker, which lives on index_directory()'s stack.
        if (committing_) {
            snap = *committing_;
            snap.elapsed_ms +=
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - committing_since_)
                    .count();
        }
        return snap;
    }

    auto pipeline_progress = active_pipeline_->get_progress();

    // Phase derivation.
    //
    // The ProgressTracker exposes is_scanning (1 while scan_directory
    // walks the tree, 0 once set_total has flipped it). After scanning
    // completes the Processor stage drains files; once
    // processed >= total we treat the residual time as "merging" — the
    // Integrator is finishing posting-list flushes and the symbol/ref
    // joins. This three-way derivation (scanning vs indexing vs merging)
    // matches how the JSON consumer reasons about user-visible progress.
    if (pipeline_progress.is_scanning) {
        snap.phase = IndexingPhase::Scanning;
    } else if (pipeline_progress.total_files == 0 ||
               pipeline_progress.files_processed >=
                   pipeline_progress.total_files) {
        // Empty corpus (total==0 after set_total) and post-process
        // (processed>=total) both surface as Merging — the Pipeline is
        // wrapping up its final stages and there is no per-file
        // progress left for the user to observe.
        snap.phase = IndexingPhase::Merging;
    } else {
        snap.phase = IndexingPhase::Indexing;
    }

    // The acceptance JSON uses "files_scanned" for the live counter.
    // Map to ProgressTracker semantics:
    //   - During scan: surface the Scanner's live scanned-files counter
    //     so /status polling shows discovery moving even before
    //     set_total flips the phase. files_total stays 0 until the
    //     scanner finishes (we don't know the final count yet), which
    //     is the documented "scanning" semantics.
    //   - After scan (indexing/merging): surface files_processed since
    //     the scanner counter is frozen at the total and the user wants
    //     to see the Processor stage advancing.
    if (pipeline_progress.is_scanning) {
        snap.files_scanned = pipeline_progress.files_scanned;
    } else {
        snap.files_scanned = pipeline_progress.files_processed;
    }
    snap.files_total = pipeline_progress.total_files;

    // Percent-complete: clamp to [0, 100]. During scanning we expose 0
    // (we don't know total yet); during indexing it's processed/total;
    // during merging it's pinned at 100 because every file has been
    // processed and the residual work is index-side bookkeeping that
    // the user shouldn't interpret as additional file progress.
    if (snap.phase == IndexingPhase::Scanning) {
        snap.percent_complete = 0;
    } else if (snap.phase == IndexingPhase::Merging) {
        snap.percent_complete = 100;
    } else if (snap.files_total > 0) {
        int pct = static_cast<int>(
            (static_cast<int64_t>(snap.files_scanned) * 100) /
            snap.files_total);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        snap.percent_complete = pct;
    } else {
        snap.percent_complete = 0;
    }

    snap.elapsed_ms = pipeline_progress.elapsed.count();
    return snap;
}

// -- Single-file operations ---------------------------------------------------

// Shared full re-parse for the single-file write APIs (index_file /
// update_file): runs the same extraction the bulk pipeline uses and merges
// through a symbols-only FileIntegrator wired to ref_tracker_ /
// symbol_location_index_. Caller holds snapshot_mu_, has already stored the
// content under `file_id`, and re-resolves references (process_all_references)
// once when this returns true — once per write, or once per batch.
bool MasterIndex::reparse_file_symbols(const std::string& path, FileID file_id,
                                       int64_t size) {
    if (!single_processor_) {
        single_processor_ = std::make_unique<FileProcessor>(
            config_, file_service_, &trigram_index_);
        single_integrator_ = std::make_unique<FileIntegrator>(
            /*trigram_index=*/nullptr, &ref_tracker_,
            /*postings_index=*/nullptr);
        single_integrator_->set_file_content_store(file_content_store_.get());
        single_integrator_->set_symbol_location_index(&symbol_location_index_);
    }
    FileTask task;
    task.path = path;
    task.size = size;
    task.preloaded_id = file_id;
    auto processed = single_processor_->process_single(task);
    if (processed.has_error || processed.file_id == FileID{0}) return false;
    single_integrator_->integrate_file(processed);
    return true;
}

namespace {
// file_map keys are generic forward-slash paths (the scanner stores
// generic_string). Public path-taking entry points accept native spellings
// (watcher events, CLI args on Windows) and normalize here so they address
// the same keys instead of aliasing a second entry per file.
std::string generic_path(std::string p) {
#ifdef _WIN32
    std::replace(p.begin(), p.end(), '\\', '/');
#endif
    return p;
}
}  // namespace

FileSnapshot& MasterIndex::draft_snapshot(
    std::shared_ptr<FileSnapshot>& work) const {
    if (!work) work = std::make_shared<FileSnapshot>(*load_snapshot());
    return *work;
}

FileID MasterIndex::draft_lookup(const std::shared_ptr<FileSnapshot>& work,
                                 const std::string& path) const {
    if (work) {
        auto it = work->file_map.find(path);
        return it == work->file_map.end() ? FileID{0} : it->second;
    }
    auto snap = load_snapshot();
    auto it = snap->file_map.find(path);
    return it == snap->file_map.end() ? FileID{0} : it->second;
}

bool MasterIndex::index_file(const std::string& path_arg) {
    // bulk_mu_ first: the bulk clear->publish span in index_directory must
    // never observe a concurrent incremental write (see the INVARIANT at
    // publish_snapshot below). An incremental write waits out the whole
    // bulk window; callers that cannot block (the efsw callback thread)
    // must route through a debouncer instead of calling this directly.
    std::lock_guard<std::mutex> bulk_lock(bulk_mu_);
    // snapshot_mu_ serializes the whole single-file composite write (per-index
    // publish + file-snapshot swap) as a unit, so a concurrent reader never
    // sees a file present in one index but missing from the file map. Reads are
    // lock-free (RCU snapshots).
    std::lock_guard<std::mutex> snap_lock(snapshot_mu_);
    StagedWrite staged(*this);
    std::shared_ptr<FileSnapshot> work;
    bool parsed = false;
    const bool indexed = index_file_locked(generic_path(path_arg), work, parsed);
    if (parsed) ref_tracker_.process_all_references();
    staged.commit(std::move(work));
    return indexed;
}

bool MasterIndex::index_file_locked(const std::string& path,
                                    std::shared_ptr<FileSnapshot>& work,
                                    bool& parsed) {
    if (path.empty()) return false;
    if (!std::filesystem::exists(path)) return false;
    // Same admission rule as the bulk scanner: a watch event for a symlink
    // (or a path under a symlinked directory) must not index what it points
    // at when the scan would have refused it.
    if (!path_admissible_for_index(path, config_.project.root,
                                   config_.index.follow_symlinks)) {
        return false;
    }
    // Attribute gate, path-only: an attribute that does not activate Index
    // keeps its files out of the index entirely, so they cost nothing to hold
    // and appear nowhere. Content heuristics cannot run here — there is no
    // content yet — which is why this reads the path classification alone.
    if (!attr_registry_.activates(path_classifier_.classify(
                                      relative_to_project_root(path)),
                                  Capability::Index)) {
        return false;
    }

    // Load content through FileService. A content entry the store already
    // held for the path (no index generation refers to it) is retired.
    const FileID prior_content_id = file_content_store_->path_to_id(path);
    auto result = file_service_->load_file_from_disk(path);
    if (!result) return false;
    FileID file_id = result.value();
    if (prior_content_id != file_id) retire_content(prior_content_id);

    auto content_sv = file_content_store_->get_content(file_id);
    if (content_sv.empty()) return false;
    // The bulk pipeline's check on loaded content: a binary without a telling
    // extension (an executable built in the root) is no source file.
    if (binary_detector_.is_binary_by_magic_number(content_sv)) {
        retire_content(file_id);
        return false;
    }

    trigram_index_.index_file(file_id, content_sv);
    postings_index_.index_file(file_id, content_sv,
                               data_cap(config_, path, content_sv));
    // Full re-parse: index_file shared update_file's defect — it indexed
    // text (trigram+postings) but never extracted symbols, so a file added
    // through this API was invisible to every symbol endpoint.
    parsed |= reparse_file_symbols(path, file_id,
                                   static_cast<int64_t>(content_sv.size()));
    record_file_in_snapshot(draft_snapshot(work), path, file_id, FileID{0},
                            false);

    processed_files_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool MasterIndex::update_file(const std::string& path_arg,
                              std::string_view content) {
    // bulk_mu_ first: mutual exclusion with the bulk window (see index_file).
    std::lock_guard<std::mutex> bulk_lock(bulk_mu_);
    // snapshot_mu_ serializes the whole composite write (see index_file).
    std::lock_guard<std::mutex> snap_lock(snapshot_mu_);
    StagedWrite staged(*this);
    std::shared_ptr<FileSnapshot> work;
    bool parsed = false;
    const bool updated =
        update_file_locked(generic_path(path_arg), content, work, parsed);
    if (parsed) ref_tracker_.process_all_references();
    staged.commit(std::move(work));
    return updated;
}

bool MasterIndex::update_file_locked(const std::string& path,
                                     std::string_view content,
                                     std::shared_ptr<FileSnapshot>& work,
                                     bool& parsed) {
    if (path.empty() || content.empty()) return false;
    if (!std::filesystem::exists(path)) return false;
    if (!path_admissible_for_index(path, config_.project.root,
                                   config_.index.follow_symlinks)) {
        return false;
    }

    if (static_cast<int64_t>(content.size()) > config_.index.max_file_size) {
        return false;
    }
    return write_content_locked(path, content, work, parsed);
}

bool MasterIndex::write_content_locked(const std::string& path,
                                       std::string_view content,
                                       std::shared_ptr<FileSnapshot>& work,
                                       bool& parsed) {
    const FileID old_id = draft_lookup(work, path);
    const bool existed = old_id != FileID{0};
    if (existed) remove_file_from_indexes(old_id, path);

    FileID new_id = file_content_store_->add_file(path, content);
    if (new_id == FileID{0}) return false;
    // New bytes came in under a new id; the old id's bytes serve readers of
    // the current generation until this write's commit publishes.
    if (existed && old_id != new_id) retire_content(old_id);

    trigram_index_.index_file(new_id, content);
    postings_index_.index_file(new_id, content,
                               data_cap(config_, path, content));

    // Full re-parse. update_file used to rebuild only trigram+postings, so
    // every update permanently dropped the file's symbols, references and
    // scopes (remove_file_from_indexes above erased them and nothing re-added
    // them).
    parsed |= reparse_file_symbols(path, new_id,
                                   static_cast<int64_t>(content.size()));

    record_file_in_snapshot(draft_snapshot(work), path, new_id, old_id,
                            existed);
    return true;
}

bool MasterIndex::remove_file(const std::string& path_arg) {
    // bulk_mu_ first: mutual exclusion with the bulk window (see index_file).
    std::lock_guard<std::mutex> bulk_lock(bulk_mu_);
    // snapshot_mu_ serializes the whole composite write and spans the file_map
    // lookup so two concurrent removals can't both act on the same id.
    std::lock_guard<std::mutex> snap_lock(snapshot_mu_);
    StagedWrite staged(*this);
    std::shared_ptr<FileSnapshot> work;
    remove_file_locked(generic_path(path_arg), work);
    staged.commit(std::move(work));
    return true;
}

bool MasterIndex::remove_file_locked(const std::string& path,
                                     std::shared_ptr<FileSnapshot>& work) {
    const FileID file_id = draft_lookup(work, path);
    if (file_id == FileID{0}) return false;

    remove_file_from_indexes(file_id, path);
    // The bytes stay readable until this write's commit has published: a
    // reader of the current generation may still verify against them.
    retire_content(file_id);
    retire_content(file_content_store_->path_to_id(path));

    FileSnapshot& next = draft_snapshot(work);
    next.file_map.erase(path);
    next.reverse_file_map.erase(file_id);
    next.file_attrs.erase(file_id);

    processed_files_.fetch_sub(1, std::memory_order_relaxed);
    return true;
}

namespace {
bool read_file_bytes(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    try {
        out.assign(std::istreambuf_iterator<char>(in),
                   std::istreambuf_iterator<char>());
    } catch (const std::ios_base::failure&) {
        return false;  // libstdc++ throws when a read fails.
    }
    return in.good() || in.eof();
}
}  // namespace

size_t MasterIndex::apply_file_changes(const FileChangeBatch& batch) {
    if (batch.removed.empty() && batch.indexed.empty()) return 0;
    // Same lock order as the single-file writes: bulk_mu_ -> snapshot_mu_.
    std::lock_guard<std::mutex> bulk_lock(bulk_mu_);
    std::lock_guard<std::mutex> snap_lock(snapshot_mu_);

    // Stage every sub-index, so the batch costs each one snapshot copy and one
    // publish rather than one per file. A throw closes the windows and leaves
    // the file snapshot unpublished, so a half-written file stays invisible.
    StagedWrite staged(*this);

    std::shared_ptr<FileSnapshot> work;
    bool parsed = false;
    const size_t changed =
        apply_file_changes_locked(batch, Unreadable::Keep, work, parsed);
    if (parsed) ref_tracker_.process_all_references();

    // The sub-indexes and the file snapshot publish as one commit.
    staged.commit(std::move(work));
    return changed;
}

size_t MasterIndex::apply_file_changes_locked(
    const FileChangeBatch& batch, Unreadable unreadable,
    std::shared_ptr<FileSnapshot>& work, bool& parsed) {
    size_t changed = 0;
    auto could_not_read = [&](const std::string& path) {
        if (unreadable == Unreadable::Remove && remove_file_locked(path, work)) {
            ++changed;
        }
    };
    for (const auto& removed : batch.removed) {
        if (remove_file_locked(generic_path(removed), work)) ++changed;
    }
    std::string bytes;
    for (const auto& indexed : batch.indexed) {
        const std::string path = generic_path(indexed);
        const FileID id = draft_lookup(work, path);
        // Index what a scan would. A file the scanner skips (emptied, grown
        // too large, turned binary, replaced by a symlink or by something
        // that is no regular file) leaves the index instead of serving its
        // old bytes; unchanged bytes cost no re-parse.
        std::error_code ec;
        const bool regular = std::filesystem::is_regular_file(path, ec);
        const auto size = regular ? std::filesystem::file_size(path, ec) : 0;
        std::error_code exists_ec;
        if (ec && (std::filesystem::exists(path, exists_ec) || exists_ec)) {
            could_not_read(path);
            continue;
        }
        if (size == 0 ||
            static_cast<int64_t>(size) > config_.index.max_file_size) {
            if (remove_file_locked(path, work)) ++changed;
            continue;
        }
        if (id == FileID{0}) {
            if (index_file_locked(path, work, parsed)) ++changed;
            continue;
        }
        if (!path_admissible_for_index(path, config_.project.root,
                                       config_.index.follow_symlinks)) {
            if (remove_file_locked(path, work)) ++changed;
            continue;
        }
        if (!read_file_bytes(path, bytes)) {
            could_not_read(path);
            continue;
        }
        // Again: it can have been written since its size was asked for.
        if (bytes.empty() ||
            static_cast<int64_t>(bytes.size()) > config_.index.max_file_size) {
            if (remove_file_locked(path, work)) ++changed;
            continue;
        }
        if (bytes == file_content_store_->get_content(id)) continue;
        if (binary_detector_.is_binary_by_magic_number(bytes)) {
            if (remove_file_locked(path, work)) ++changed;
            continue;
        }
        if (update_file_locked(path, bytes, work, parsed)) {
            ++changed;
        } else {
            could_not_read(path);
        }
    }
    return changed;
}

// -- From the index of another worktree ---------------------------------------

namespace {
/// The same file gives the same symbols, attributes and index entries.
bool same_index_rules(const Config& a, const Config& b) {
    return a.index == b.index && a.include == b.include &&
           a.exclude == b.exclude && a.attribute_defs == b.attribute_defs &&
           a.attributes == b.attributes;
}
}  // namespace

std::optional<FileChangeBatch> MasterIndex::changes_from(
    const FileSnapshot& work) const {
    const FileScanner scanner(config_);
    const ScanResult scan = scanner.scan();
    if (!scan.error.empty()) return std::nullopt;

    // Reading every file is most of the work here, and it shares nothing.
    std::vector<char> differs(scan.tasks.size());
    std::atomic<size_t> next{0};
    auto compare = [&] {
        std::string bytes;
        for (size_t i;
             !stop_requested() && (i = next.fetch_add(1)) < scan.tasks.size();) {
            const std::string& path = scan.tasks[i].path;
            const auto known = work.file_map.find(path);
            const auto held =
                known == work.file_map.end()
                    ? nullptr
                    : file_content_store_->get_file(known->second);
            differs[i] = !held || !read_file_bytes(path, bytes) ||
                         bytes != held->view();
        }
    };
    {
        const size_t helpers =
            std::min<size_t>({std::thread::hardware_concurrency(), 8,
                              scan.tasks.size() / 256});
        std::vector<std::jthread> threads;
        threads.reserve(helpers);
        for (size_t i = 0; i < helpers; ++i) threads.emplace_back(compare);
        compare();
    }
    if (stop_requested()) return std::nullopt;

    FileChangeBatch changes;
    absl::flat_hash_set<std::string_view> here;
    here.reserve(scan.tasks.size());
    for (size_t i = 0; i < scan.tasks.size(); ++i) {
        here.insert(scan.tasks[i].path);
        if (differs[i]) changes.indexed.push_back(scan.tasks[i].path);
    }
    for (const auto& [path, id] : work.file_map) {
        if (!here.contains(path)) changes.removed.push_back(path);
    }
    // The order gives the new files their ids.
    std::sort(changes.indexed.begin(), changes.indexed.end());
    std::sort(changes.removed.begin(), changes.removed.end());
    return changes;
}

bool MasterIndex::index_from(MasterIndex& sibling, const MakeTrue& make_true) {
    // Only an empty index starts from another, and never from an empty one:
    // so two of them cannot wait for each other's bulk_mu_.
    if (file_count() != 0 || sibling.file_count() == 0 ||
        !same_index_rules(config_, sibling.config_)) {
        return false;
    }
    const std::filesystem::path root(config_.project.root);
    auto path_here = [&](const std::string& path) {
        return (root / sibling.relative_to_project_root(path)).generic_string();
    };

    const auto t_start = std::chrono::steady_clock::now();
    // A save there is over soon. A build is not: this one is as fast.
    std::unique_lock<std::mutex> their_writes(sibling.bulk_mu_,
                                              std::defer_lock);
    while (!their_writes.try_lock()) {
        if (stop_requested() || sibling.is_indexing()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto theirs = sibling.load_snapshot();
    if (sibling.incomplete() || theirs->file_count() == 0 || stop_requested()) {
        return false;
    }

    std::lock_guard<std::mutex> snap_lock(snapshot_mu_);
    StagedWrite staged(*this);
    bool committed = false;
    // Before the staging windows close: that publishes what is in them.
    auto unwind = make_scope_exit([&] {
        if (committed) return;
        trigram_index_.clear();
        ref_tracker_.clear();
        postings_index_.clear();
        symbol_location_index_.clear();
        file_content_store_->clear();
    });
    auto work = std::make_shared<FileSnapshot>();
    work->file_map.reserve(theirs->file_map.size());
    work->reverse_file_map.reserve(theirs->file_map.size());
    for (const auto& [id, path] : theirs->reverse_file_map) {
        std::string here = path_here(path);
        work->file_map.emplace(here, id);
        work->reverse_file_map.emplace(id, std::move(here));
    }
    work->file_attrs = theirs->file_attrs;
    file_content_store_->copy_from(*sibling.file_content_store_, path_here);
    trigram_index_.copy_from(sibling.trigram_index_);
    postings_index_.copy_from(sibling.postings_index_);
    symbol_location_index_.copy_from(sibling.symbol_location_index_);
    const bool same_bindings =
        ref_tracker_.copy_from(sibling.ref_tracker_, [&](FileID id) {
            const auto it = work->reverse_file_map.find(id);
            return it == work->reverse_file_map.end() ? std::string()
                                                      : it->second;
        });
    their_writes.unlock();

    const auto t_copied = std::chrono::steady_clock::now();
    processed_files_.store(work->file_count(), std::memory_order_release);
    ref_tracker_.set_counts_wait(true);
    const std::optional<size_t> changed = make_true(work);
    ref_tracker_.set_counts_wait(false);
    if (!changed || stop_requested()) return false;
    const auto t_applied = std::chrono::steady_clock::now();
    if (*changed != 0 || !same_bindings) ref_tracker_.rebind_all_references();
    total_files_.store(work->file_count(), std::memory_order_release);
    side_effects_missing_ = true;
    committed = true;
    staged.commit(std::move(work));
    auto ms = [](auto from, auto to) {
        return std::chrono::duration<double, std::milli>(to - from).count();
    };
    std::fprintf(stderr,
                 "lci: index stages: copy=%.1fms changes=%.1fms bind=%.1fms "
                 "files=%d changed=%zu\n",
                 ms(t_start, t_copied), ms(t_copied, t_applied),
                 ms(t_applied, std::chrono::steady_clock::now()), file_count(),
                 *changed);
    return true;
}

bool MasterIndex::index_contents(
    MasterIndex& live, ScanResult listed,
    const std::function<bool(const std::vector<FileTask>& admitted,
                             const TakesFile&)>& read,
    std::string& error) {
    std::lock_guard<std::mutex> bulk_lock(bulk_mu_);
    of_the_disk_ = false;
    FileScanner(config_).admit(listed);
    if (!listed.error.empty()) {
        error = listed.error;
        return false;
    }
    // The disk cannot give back what the store lets go of. Until the end it
    // holds the replaced contents too, so the limit applies to what is left.
    file_content_store_->keep_everything();
    int64_t bytes = 0;
    for (const FileTask& task : listed.tasks) bytes += task.size;
    const int64_t limit = config_.performance.max_memory_mb;  // 0: none
    if (limit > 0 && bytes / (1024 * 1024) >= limit) {
        error = "the files of the commit take more than "
                "performance.max_memory_mb";
        return false;
    }

    error = "the index of the files on the disk is empty or not complete";
    const std::filesystem::path root(config_.project.root);
    const bool done = index_from(
        live,
        [&](std::shared_ptr<FileSnapshot>& work) -> std::optional<size_t> {
            if (stop_requested()) return std::nullopt;
            size_t changed = 0;
            bool parsed = false;
            bool written = true;
            absl::flat_hash_set<std::string> here;
            const auto take = [&](const std::string& path,
                                  std::string_view content) {
                if (stop_requested()) return false;
                if (binary_detector_.is_binary_by_magic_number(content)) {
                    return true;
                }
                std::string full = (root / path).generic_string();
                const FileID id = draft_lookup(work, full);
                const auto held =
                    id == FileID{0} ? nullptr : file_content_store_->get_file(id);
                if (!held || !same_lines(held->view(), content)) {
                    written &= write_content_locked(full, content, work, parsed);
                    ++changed;
                }
                here.insert(std::move(full));
                return true;
            };
            if (!read(listed.tasks, take) || !written) {
                error = "git did not give the files of the commit";
                return std::nullopt;
            }
            if (stop_requested()) return std::nullopt;
            std::vector<std::string> gone;
            for (const auto& [path, id] : work->file_map) {
                if (!here.contains(path)) gone.push_back(path);
            }
            std::sort(gone.begin(), gone.end());
            for (const auto& path : gone) {
                if (stop_requested()) return std::nullopt;
                if (remove_file_locked(path, work)) ++changed;
            }
            return changed;
        });
    if (!done && stop_requested()) error = "the server is shutting down";
    return done;
}

// -- Lifecycle ----------------------------------------------------------------

bool MasterIndex::clear() {
    if (is_indexing_.load(std::memory_order_acquire) != 0) {
        return false;
    }

    trigram_index_.clear();
    ref_tracker_.clear();
    postings_index_.clear();
    symbol_location_index_.clear();
    file_content_store_->clear();
    dictionary_.store(nullptr, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(snapshot_mu_);
        snapshot_.store(std::make_shared<const FileSnapshot>(),
                        std::memory_order_release);
    }

    processed_files_.store(0, std::memory_order_release);
    total_files_.store(0, std::memory_order_release);
    indexing_time_ns_.store(0, std::memory_order_release);

    return true;
}

// -- Statistics ---------------------------------------------------------------

MasterIndexStats MasterIndex::get_stats() const {
    MasterIndexStats stats;
    stats.total_files = file_count();
    stats.total_symbols = ref_tracker_.get_reference_stats().total_symbols;
    stats.total_references = ref_tracker_.get_reference_stats().total_references;
    stats.indexing_time_ns = indexing_time_ns_.load(std::memory_order_acquire);
    stats.is_indexing = is_indexing_.load(std::memory_order_acquire) != 0;
    stats.processed_files = processed_files_.load(std::memory_order_acquire);
    stats.total_files_to_process = total_files_.load(std::memory_order_acquire);
    return stats;
}

int MasterIndex::file_count() const {
    return load_snapshot()->file_count();
}

size_t MasterIndex::index_size_bytes() const {
    return memory_breakdown().total();
}

IndexMemoryBreakdown MasterIndex::memory_breakdown() const {
    IndexMemoryBreakdown m;

    // Postings: interned token strings + 8 B per (file, offset) posting +
    // 4 B per reverse-key id (the actual storage shapes; see the Snapshot
    // comment in reference_tracker.h).
    const auto pstats = postings_index_.memory_stats();
    m.postings_bytes = pstats.token_string_bytes +
                       pstats.posting_entries * 8 +
                       pstats.reverse_key_entries * 4;

    // Reference tracker: stored refs + interned name pool, and symbols.
    {
        auto snap = ref_tracker_.pin();
        size_t ref_count = 0;
        for (const auto& [fid, vec] : snap->refs_by_file) {
            (void)fid;
            ref_count += vec.size();
        }
        m.references_bytes = ref_count * sizeof(StoredRef);
        for (const auto& name : snap->ref_names) m.references_bytes += name.size();
        m.symbols_bytes = static_cast<size_t>(snap->symbols.size()) *
                          sizeof(EnhancedSymbol);
    }

    // Per-file trigram blooms (the bulk prefilter).
    m.trigram_bloom_bytes = trigram_index_.bloom_bytes();

    // Content store (mmap-retained content reports its mapped size).
    m.content_store_bytes =
        static_cast<size_t>(file_content_store_->get_memory_usage());

    return m;
}

bool MasterIndex::is_indexing() const {
    return is_indexing_.load(std::memory_order_acquire) != 0;
}

// -- Sub-index access ---------------------------------------------------------

TrigramIndex& MasterIndex::trigram_index() { return trigram_index_; }
const TrigramIndex& MasterIndex::trigram_index() const { return trigram_index_; }

ReferenceTracker& MasterIndex::ref_tracker() { return ref_tracker_; }
const ReferenceTracker& MasterIndex::ref_tracker() const { return ref_tracker_; }

PostingsIndex& MasterIndex::postings_index() { return postings_index_; }
const PostingsIndex& MasterIndex::postings_index() const { return postings_index_; }

SymbolLocationIndex& MasterIndex::symbol_location_index() {
    return symbol_location_index_;
}
const SymbolLocationIndex& MasterIndex::symbol_location_index() const {
    return symbol_location_index_;
}

FileContentStore& MasterIndex::file_content_store() {
    return *file_content_store_;
}
const FileContentStore& MasterIndex::file_content_store() const {
    return *file_content_store_;
}

std::shared_ptr<FileContentStore> MasterIndex::file_content_store_ptr() {
    return file_content_store_;
}

const Config& MasterIndex::config() const { return config_; }

PathAttrId MasterIndex::get_file_attr(FileID file_id) const {
    return load_snapshot()->attr_of(file_id);
}

// -- Private helpers ----------------------------------------------------------

// Repo-relative view of a path for the classifier: its rules key on segments
// like "vendor/" and "_examples/" measured from the project root.
std::string_view MasterIndex::relative_to_project_root(
    std::string_view path) const {
    const std::string& root = config_.project.root;
    if (!root.empty() && path.rfind(root, 0) == 0) {
        path.remove_prefix(root.size());
        while (!path.empty() && path.front() == '/') path.remove_prefix(1);
    }
    return path;
}

PathAttrId MasterIndex::classify_file_attr(const std::string& path,
                                         FileID file_id) const {
    std::string_view rel = relative_to_project_root(path);
    // Content heuristics (minified single-line, generated header) read the
    // already-stored content — index write path only, never on reads.
    std::string_view content;
    if (file_id != 0 && file_content_store_) {
        content = file_content_store_->get_content(file_id);
    }
    return path_classifier_.classify(rel, content);
}

void MasterIndex::publish_snapshot(std::shared_ptr<FileSnapshot> snap) {
    // Derived view, computed ONCE per snapshot. Sorted so the read path
    // inherits a deterministic scan order (karpathy #4) instead of the
    // hash-map order the file_map walk would give it.
    snapshot_publish_count_.fetch_add(1, std::memory_order_acq_rel);
    snap->searchable_ids.clear();
    snap->searchable_ids.reserve(snap->file_map.size());
    for (const auto& [path_unused, fid] : snap->file_map) {
        if (attr_registry_.activates(snap->attr_of(fid), Capability::Search)) {
            snap->searchable_ids.push_back(fid);
        }
    }
    std::sort(snap->searchable_ids.begin(), snap->searchable_ids.end());
    snapshot_.store(std::move(snap), std::memory_order_release);
}

void MasterIndex::record_file_in_snapshot(FileSnapshot& next,
                                          const std::string& path,
                                          FileID new_id, FileID old_id,
                                          bool existed) {
    if (existed) {
        next.file_map.erase(path);
        next.reverse_file_map.erase(old_id);
        next.file_attrs.erase(old_id);
    }

    next.file_map[path] = new_id;
    next.reverse_file_map[new_id] = path;
    PathAttrId attr = classify_file_attr(path, new_id);
    if (attr != kFallbackAttr) {
        next.file_attrs[new_id] = attr;
    } else {
        next.file_attrs.erase(new_id);
    }
}

void MasterIndex::remove_file_from_indexes(FileID file_id,
                                            const std::string& /*path*/) {
    trigram_index_.remove_file(file_id);
    postings_index_.remove_file(file_id);
    ref_tracker_.remove_file(file_id);
    symbol_location_index_.remove_file(file_id);
}

}  // namespace lci
