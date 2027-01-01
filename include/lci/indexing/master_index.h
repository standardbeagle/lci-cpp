#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
#include <string>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include <lci/config.h>
#include <lci/core/atomic_shared_ptr.h>
#include <lci/core/file_content_store.h>
#include <lci/core/file_service.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/symbol_store.h>
#include <lci/core/trigram.h>
#include <lci/indexing/binary_detector.h>
#include <lci/indexing/pipeline.h>
#include <lci/indexing/pipeline_progress.h>
#include <lci/search/search_options.h>
#include <lci/types.h>

namespace lci {

struct IndexConsistencyReport;

/// Immutable snapshot of file path <-> FileID mappings.
///
/// Snapshots are swapped atomically so readers never block.
/// Writers create a copy-on-write clone, modify it, and store it atomically.
struct FileSnapshot {
    absl::flat_hash_map<std::string, FileID> file_map;
    absl::flat_hash_map<FileID, std::string> reverse_file_map;
    /// Per-file attribute tag (PathAttr), computed ONCE on the indexing
    /// write path by the config-aware PathClassifier. Files absent from the
    /// map are Production. Lock-free O(1) read; readers never re-run globs.
    absl::flat_hash_map<FileID, PathAttrId> file_attrs;

    /// File ids whose attribute activates Capability::Search, sorted.
    /// Precomputed at publish because it is read on EVERY query and changes
    /// only when the index does. Deriving it per search cost ~10ms on the
    /// fastapi corpus: each file needed a file_attrs probe, and both
    /// search() and find_candidate_files() paid it independently.
    std::vector<FileID> searchable_ids;

    PathAttrId attr_of(FileID id) const {
        auto it = file_attrs.find(id);
        return it != file_attrs.end() ? it->second : kFallbackAttr;
    }

    int file_count() const {
        return static_cast<int>(file_map.size());
    }
};

/// Statistics for the MasterIndex.
struct MasterIndexStats {
    int total_files{};
    int total_symbols{};
    int total_references{};
    int64_t indexing_time_ns{};
    bool is_indexing{};
    int64_t processed_files{};
    int64_t total_files_to_process{};
};

/// Estimated bytes per index component -- a content census, not container
/// overhead (same convention as `lci debug memprofile`).
struct IndexMemoryBreakdown {
    size_t postings_bytes{};       // interned tokens + postings + reverse keys
    size_t references_bytes{};     // stored refs + interned ref-name pool
    size_t symbols_bytes{};        // EnhancedSymbol table
    size_t trigram_bloom_bytes{};  // per-file trigram blooms
    size_t content_store_bytes{};  // file contents (mapped size when mmapped)

    size_t total() const {
        return postings_bytes + references_bytes + symbols_bytes +
               trigram_bloom_bytes + content_store_bytes;
    }
};

/// Owns all sub-indexes and orchestrates indexing.
///
/// The MasterIndex is the top-level coordinator that:
///   - Owns TrigramIndex, ReferenceTracker, PostingsIndex, SymbolLocationIndex,
///     FileContentStore, and their supporting state.
///   - Manages the file snapshot (path <-> FileID) with atomic swap for lock-free reads.
///   - Coordinates full directory indexing through the Pipeline.
///   - Supports single-file IndexFile / UpdateFile / RemoveFile with fine-grained locking.
///   - Tracks progress atomically (isIndexing, totalFiles, processedFiles).
///
class ProjectDictionary;
class SideEffectAnalyzer;

/// Thread safety:
///   - load_snapshot() is lock-free.
///   - index_directory() holds bulk_mu_ for its whole run (blocks other bulk
///     ops and the single-file writers, not reads).
///   - index_file / update_file / remove_file acquire bulk_mu_ BEFORE
///     snapshot_mu_: an incremental write waits out a bulk run's whole
///     clear->publish window rather than racing it (the INVARIANT in
///     master_index.cpp). Lock order is bulk_mu_ -> snapshot_mu_.
///   - clear() holds both mu_ and snapshot_mu_.
/// One watch batch for MasterIndex::apply_file_changes: paths to drop, and
/// paths to index from disk (fresh, or re-read and replaced when indexed).
struct FileChangeBatch {
    std::vector<std::string> removed;
    std::vector<std::string> indexed;
};

class MasterIndex {
  public:
    explicit MasterIndex(const Config& config);
    ~MasterIndex();

    MasterIndex(const MasterIndex&) = delete;
    MasterIndex& operator=(const MasterIndex&) = delete;

    // -- Directory indexing ---------------------------------------------------

    /// Indexes all files in a directory tree using the pipeline.
    /// Blocks until indexing completes. Returns false if already indexing, or
    /// if the run was refused or cancelled; build_error() then says why.
    ///
    /// `sibling` is the index of another worktree of the same repository. An
    /// empty index starts from what that one holds, sharing it, and reads in
    /// only the files whose bytes differ here. It builds from scratch all the
    /// same when the two have other index rules or too little in common.
    bool index_directory(const std::string& root,
                         MasterIndex* sibling = nullptr);

    /// Why the last index_directory() call returned false.
    std::string build_error() const;

    /// True after a run threw while it was writing the new generation: what
    /// readers see is a mix of two. The next run that succeeds ends it.
    bool incomplete() const {
        return incomplete_.load(std::memory_order_acquire);
    }

    /// Requests cooperative cancellation of any in-flight `index_directory`
    /// call. Safe to call from any thread. The flag is sticky for the
    /// duration of the active run; the next `index_directory` call clears
    /// it on entry. If no run is active, marks the next run to abort
    /// at its earliest checkpoint.
    void request_stop();
    /// Takes back a stop that was meant for a run that is over.
    void forget_stop();

    /// Returns true if cancellation has been requested for the current or
    /// most recent indexing run. Cleared at the start of the next run.
    bool stop_requested() const;

    /// Whether request_stop() has a pipeline to pass the request on to.
    bool has_active_pipeline() const;

    // -- Single-file operations -----------------------------------------------

    /// Indexes a single file into the index.
    bool index_file(const std::string& path);

    /// Updates a file in the index with new content.
    bool update_file(const std::string& path, std::string_view content);

    /// Removes a file from the index.
    bool remove_file(const std::string& path);

    /// Applies a batch as ONE composite write: the sub-indexes stage, the
    /// references re-resolve once and the file snapshot publishes once,
    /// where index_file/remove_file pay a snapshot copy, a re-resolve and a
    /// publish per file. Removals apply first. An indexed path whose bytes are
    /// unchanged is left alone; one now empty or past max_file_size is
    /// removed, as a scan would skip it. Returns the paths whose index state
    /// changed. Same locking as the single-file writes.
    size_t apply_file_changes(const FileChangeBatch& batch);

    // -- Lifecycle -------------------------------------------------------------

    /// Clears all indexed data. Fails if indexing is in progress.
    bool clear();

    // -- Lock-free reads ------------------------------------------------------

    /// Runs `read` so that everything it reads comes from one index
    /// generation. The stores (file snapshot, trigram/postings/references/
    /// symbols, file content) publish one after another, so a read that
    /// overlaps a commit could take its candidates from one generation and
    /// its file map or bytes from the next (models/README.md F2). Every
    /// commit is bracketed by publish_seq_ (odd while it publishes), and a
    /// read that saw it move runs again; while a commit is mid-publish the
    /// read waits for it. Lock-free: no reader takes a mutex, and a commit is
    /// a few pointer swaps. `read` must have no side effect it cannot repeat.
    template <typename Read>
    auto read_one_generation(Read&& read) const -> decltype(read()) {
        for (;;) {
            const uint64_t before = publish_seq_.load(std::memory_order_seq_cst);
            if ((before & 1U) != 0U) {
                std::this_thread::yield();
                continue;
            }
            auto result = read();
            if (publish_seq_.load(std::memory_order_seq_cst) == before) {
                return result;
            }
        }
    }

    /// Commits so far (each moves publish_seq_ by two). For tests.
    uint64_t generation_commit_count() const {
        return publish_seq_.load(std::memory_order_acquire) / 2;
    }

    /// Returns the current file snapshot for lock-free reads.
    std::shared_ptr<const FileSnapshot> load_snapshot() const;

    /// Returns the FileID for a path, or 0 if not found.
    FileID path_to_id(const std::string& path) const;

    /// Returns the path for a FileID, or empty string if not found.
    /// Loads the snapshot and copies the path out; for hot paths that resolve
    /// many ids per query, prefer the snapshot-scoped overload below.
    std::string id_to_path(FileID file_id) const;

    /// Snapshot-scoped path lookup: returns a string_view into `snap`'s
    /// reverse_file_map with no atomic load and no allocation. The caller holds
    /// `snap` (load_snapshot()) for the view's lifetime — load once per query
    /// and reuse across all id resolutions instead of paying a snapshot load +
    /// string copy per result.
    std::string_view id_to_path(const FileSnapshot& snap, FileID file_id) const;

    /// Cold-path recovery for a searchable file whose content was LRU-evicted
    /// from the content store: the file is still in the trigram/postings
    /// indexes and the file snapshot, so skipping it would be a silent false
    /// negative. Reloads the bytes from disk into a request-local buffer —
    /// the store is not touched and the read path stays lock-free. Returns
    /// empty on any I/O failure (then the caller skips the file).
    std::string reload_evicted_content(const FileSnapshot& snap,
                                       FileID file_id) const;

    // -- Statistics ------------------------------------------------------------

    MasterIndexStats get_stats() const;
    int file_count() const;

    /// Estimated bytes held by the index structures: interned postings,
    /// stored references + name pool, enhanced symbols, and the content
    /// store (mmap-retained content counts at its mapped size). A content
    /// census, not container overhead — same convention as
    /// `lci debug memprofile`. Replaces the /stats field that was
    /// hardcoded to 0. The sum of memory_breakdown().
    size_t index_size_bytes() const;
    IndexMemoryBreakdown memory_breakdown() const;
    bool is_indexing() const;

    /// Checks that the stores of the published generation agree
    /// (index_consistency.h). Lock-free, but walks every symbol and reference:
    /// for diagnosis, not for a query.
    IndexConsistencyReport check_consistency() const;

    /// Phase of the indexing pipeline as observed by external monitors
    /// such as /status. Maps the underlying ProgressTracker state into
    /// the four-state machine that callers expose to users.
    enum class IndexingPhase {
        Idle,      // no run active
        Scanning,  // file discovery (Scanner stage)
        Indexing,  // processing files (Processor stage)
        Merging,   // post-scan, all files processed but run still
                   // wrapping up (Integrator drain / postings flush)
    };

    /// Live snapshot of indexing progress designed for /status polling.
    ///
    /// All fields are 0 / Idle when no run is active. When a run is in
    /// flight the snapshot is read directly from the active Pipeline's
    /// ProgressTracker, which uses atomics on the hot path so reads
    /// don't block writers.
    struct IndexingProgressSnapshot {
        IndexingPhase phase{IndexingPhase::Idle};
        int files_scanned{0};
        int files_total{0};
        int percent_complete{0};  // clamped to [0, 100]
        int64_t elapsed_ms{0};
    };

    /// Returns a snapshot of the current indexing run (Merging once the
    /// files are parsed and until the run ends), or an idle snapshot when no
    /// run is in flight. Thread-safe — readers may
    /// poll while the pipeline is active without racing the writer.
    IndexingProgressSnapshot get_progress() const;

    /// Instrumentation seam: invoked on the indexing thread once per
    /// index_directory() run, after the pipeline's scan+parse phase and
    /// before the commit path touches any sub-index. It is the only
    /// deterministic vantage point on the window in which the previously
    /// published generation must still be fully readable. An exception
    /// thrown from the hook propagates out of index_directory() and so
    /// also exercises the unwind path a throwing scanner takes.
    void set_post_parse_hook(std::function<void()> hook);

    /// The same for the steps around it: the scan, which other threads can
    /// already stop; the commit, when the new generation is half written; and,
    /// only when a build breaks off while it writes, the moment after the index
    /// is marked incomplete and before the half-written generation is published.
    /// A hook must not throw at Marked: the build is unwinding already, and a
    /// second exception ends the process.
    enum class BuildStep { Scanning, Committing, Marked };
    void set_build_step_hook(std::function<void(BuildStep)> hook);

    /// File-snapshot publishes since construction. A bulk reindex must
    /// contribute EXACTLY one; incremental writers contribute one each.
    uint64_t snapshot_publish_count() const {
        return snapshot_publish_count_.load(std::memory_order_acquire);
    }

    /// Records side effects during the bulk index's extraction pass into
    /// `analyzer` (per-worker analyzers, merged per file). Set BEFORE
    /// index_directory; replaces the MCP warmup's serial whole-corpus
    /// re-parse. Watcher/incremental updates do not feed it (same
    /// staleness as the old one-shot pass).
    void set_side_effect_sink(SideEffectAnalyzer* analyzer) {
        side_effect_sink_ = analyzer;
    }

    /// Fills an empty index with file contents that are not on the disk, such
    /// as those of a commit, starting from what `live`, of the same root,
    /// holds. `listed` has every file there is, by paths relative to the root
    /// and sizes. `read` hands over the content of those the index admits, and
    /// stops when told false. A file that differs from the live one only in
    /// its line ends counts as the same. False with the reason, and still
    /// empty, when that fails or request_stop() was called.
    using TakesFile =
        std::function<bool(const std::string& path, std::string_view content)>;
    bool index_contents(
        MasterIndex& live, ScanResult listed,
        const std::function<bool(const std::vector<FileTask>& admitted,
                                 const TakesFile&)>& read,
        std::string& error);
    /// False for an index of contents: the files on the disk are others.
    bool is_of_the_disk() const { return of_the_disk_; }

    /// The words of the project as it is indexed now. The first question after
    /// a change of the index makes it anew, and those that come meanwhile
    /// wait for that one; all others read it without a lock.
    std::shared_ptr<const ProjectDictionary> dictionary() const;

    /// Fills the sink for an index that was built from a sibling's: that build
    /// extracts nothing. Parses every file, once; nothing for other indexes.
    void record_missing_side_effects();

    /// Runs `fn` holding bulk_mu_, so it can overlap neither an
    /// index_directory run (its whole clear->commit window) nor an
    /// incremental index_file/update_file/remove_file. For writers that live
    /// OUTSIDE MasterIndex but mutate state a bulk run also writes — the MCP
    /// warmup's side-effect passes and publish() write the same
    /// SideEffectAnalyzer the run stages into. `fn` must not call back into
    /// any of those four entry points (bulk_mu_ is not recursive). Blocks
    /// while a bulk run is in flight; reads stay lock-free.
    void run_exclusive_of_index_writes(const std::function<void()>& fn);

    // -- Sub-index access (non-owning) ----------------------------------------

    TrigramIndex& trigram_index();
    const TrigramIndex& trigram_index() const;

    ReferenceTracker& ref_tracker();
    const ReferenceTracker& ref_tracker() const;

    PostingsIndex& postings_index();
    const PostingsIndex& postings_index() const;

    SymbolLocationIndex& symbol_location_index();
    const SymbolLocationIndex& symbol_location_index() const;

    FileContentStore& file_content_store();
    const FileContentStore& file_content_store() const;
    std::shared_ptr<FileContentStore> file_content_store_ptr();

    const Config& config() const;

    // -- Search dispatch ------------------------------------------------------

    /// Searches for a pattern across all indexed files.
    /// Returns results with optional context lines.
    std::vector<SearchResult> search(const std::string& pattern,
                                     int max_context_lines) const;

    /// Searches with full options control.
    std::vector<SearchResult> search_with_options(
        const std::string& pattern,
        const SearchOptions& options) const;

    /// Returns the files a literal-pattern scan must visit: every indexed
    /// file except those an index with coverage certifies pattern-free
    /// (trigram narrowing over its covered files; postings token-run
    /// narrowing — see TrigramIndex::narrow / PostingsIndex::narrow).
    /// When `informative` is non-null it reports whether ANY certification
    /// applied; false means the (possibly empty) return simply mirrors the
    /// full candidate set and the caller cannot treat emptiness as "no
    /// possible match".
    std::vector<FileID> find_candidate_files(
        const std::string& pattern, bool case_insensitive,
        bool* informative = nullptr) const;

    /// Searches for symbol definitions (declarations only).
    std::vector<SearchResult> search_definitions(
        const std::string& pattern) const;

    /// The lines that hold `name` as a whole word, in code, comments and
    /// strings. The references of a symbol are among them, so this is what a
    /// count of resolved references is held against.
    struct NameLines {
        int count{};
        /// There are more than `count`; counting stopped.
        bool more{};
    };
    NameLines count_lines_with_name(const std::string& name) const;

    /// Searches for symbol references (usages only).
    std::vector<SearchResult> search_references(
        const std::string& symbol) const;

    /// Returns the file path for a given FileID (alias for id_to_path).
    std::string get_file_path(FileID file_id) const;

    /// Returns all non-deleted file IDs.
    std::vector<FileID> get_all_file_ids() const;

    /// Lock-free per-file attribute lookup (production/test/example/
    /// vendored/generated/docs). Computed once at index time; see
    /// FileSnapshot::file_attrs. For many lookups, prefer
    /// load_snapshot()->attr_of(id).
    PathAttrId get_file_attr(FileID file_id) const;

    /// Whether the project's path rules call this path, absolute or relative to
    /// the root, a test. The file need not be indexed.
    bool is_test_path(const std::string& path) const {
        return attr_registry_.is_test(classify_file_attr(path, 0));
    }

    /// Whether an indexed file is a test: the attribute it was indexed with.
    bool is_test_file(FileID file_id) const {
        return attr_registry_.is_test(get_file_attr(file_id));
    }

    /// The attribute set in force for this index (shipped ruleset + config).
    const PathAttrRegistry& attr_registry() const { return attr_registry_; }

    /// Resolves the innermost non-variable symbol whose line span covers
    /// `line` (column-agnostic; `column` only disambiguates a hit on the
    /// symbol's own first/last line). Used to stamp `context.block_type` /
    /// `context.block_name` on search rows so the CLI `--context-filter`
    /// post-filter (src/cli/rank_options.h) has the enclosing block to
    /// match. Returns nullopt when no symbol covers the line (top-level
    /// code, unparseable files). Lock-free via the SymbolLocationIndex RCU
    /// snapshot; O(log n + span) per call.
    std::optional<Symbol> enclosing_symbol_at(FileID file_id, int line,
                                              int column = 0) const;

    /// Returns the subset of `scopes` (root-relative file or directory-prefix
    /// tokens, the `lci grep/search <path>...` positional) that match NO
    /// indexed file. An empty result means every scope matches at least one
    /// indexed file. Used to fail fast when a user-supplied path exists on
    /// disk but was never indexed (gitignored, wrong extension, outside the
    /// configured root) — a bare std::filesystem::exists check on the CLI
    /// side cannot detect that, so the path-scope filter would otherwise
    /// empty the candidate set and exit 0 with zero results (silent empty).
    std::vector<std::string> scopes_without_indexed_match(
        const std::vector<std::string>& scopes) const;

  private:
    Config config_;

    /// File attribute classifier (builtins + `.lci.kdl` attributes rules).
    /// Runs only on the indexing write path.
    PathAttrRegistry attr_registry_;
    PathClassifier path_classifier_;
    BinaryDetector binary_detector_;

    /// Classifies `path` (absolute or root-relative) against the project
    /// root, consulting indexed content for the minified/generated-header
    /// heuristics when `file_id` is valid.
    PathAttrId classify_file_attr(const std::string& path, FileID file_id) const;

    /// Repo-relative view of `path` for the classifier.
    std::string_view relative_to_project_root(std::string_view path) const;

    // Sub-indexes (owned)
    TrigramIndex trigram_index_;
    SymbolLocationIndex symbol_location_index_;
    ReferenceTracker ref_tracker_;
    PostingsIndex postings_index_;
    std::shared_ptr<FileContentStore> file_content_store_;
    std::shared_ptr<FileService> file_service_;

    // Lazily built single-file re-parse machinery for update_file: a private
    // FileProcessor (tree-sitter grammar warm-up paid once) and a
    // symbols-only FileIntegrator wired to ref_tracker_ /
    // symbol_location_index_ (trigram/postings are re-indexed directly on
    // the update path). Both guarded by snapshot_mu_.
    /// Shared full re-parse for the single-file write APIs (index_file /
    /// update_file). Caller holds snapshot_mu_; content already stored.
    /// Returns true when symbols were integrated, and the caller then runs
    /// ref_tracker_.process_all_references() once.
    bool reparse_file_symbols(const std::string& path, FileID file_id,
                              int64_t size);

    // Bodies of the write APIs. Caller holds bulk_mu_ then snapshot_mu_.
    // Each mutates `work`, the file snapshot the caller publishes (copied
    // from the live one on first need), and leaves reference resolution to
    // the caller via `parsed`.
    bool index_file_locked(const std::string& path,
                           std::shared_ptr<FileSnapshot>& work, bool& parsed);
    bool update_file_locked(const std::string& path, std::string_view content,
                            std::shared_ptr<FileSnapshot>& work, bool& parsed);
    bool remove_file_locked(const std::string& path,
                            std::shared_ptr<FileSnapshot>& work);
    FileSnapshot& draft_snapshot(std::shared_ptr<FileSnapshot>& work) const;
    FileID draft_lookup(const std::shared_ptr<FileSnapshot>& work,
                        const std::string& path) const;
    /// What becomes of an indexed file that is there but cannot be read: its
    /// last own text stays, a copied one does not.
    enum class Unreadable { Keep, Remove };
    size_t apply_file_changes_locked(const FileChangeBatch& batch,
                                     Unreadable unreadable,
                                     std::shared_ptr<FileSnapshot>& work,
                                     bool& parsed);

    /// index_directory from a sibling. Caller holds bulk_mu_. False when it
    /// left the index empty, for a build from scratch.
    /// `make_true` changes the copy in the staging windows and `work`, its file
    /// map under this root, into the files here. It returns how many it
    /// changed, or nothing to give up.
    using MakeTrue = std::function<std::optional<size_t>(
        std::shared_ptr<FileSnapshot>& work)>;
    bool index_from(MasterIndex& sibling, const MakeTrue& make_true);
    /// The files to write into `work` for it to be true of the disk.
    std::optional<FileChangeBatch> changes_from(const FileSnapshot& work) const;
    /// Writes one file of any path into the staging windows and `work`.
    bool write_content_locked(const std::string& path, std::string_view content,
                              std::shared_ptr<FileSnapshot>& work,
                              bool& parsed);

    /// Opens/closes the sub-indexes' staging windows for apply_file_changes.
    void set_write_staging(bool enabled);

    std::unique_ptr<FileProcessor> single_processor_;
    std::unique_ptr<FileIntegrator> single_integrator_;

    // File snapshot (atomic swap for lock-free reads)
    AtomicSharedPtr<const FileSnapshot> snapshot_;

    // Fine-grained locks
    std::mutex snapshot_mu_;  // lightweight lock for snapshot updates
    std::mutex bulk_mu_;      // heavy lock for bulk operations

    // Atomic state
    std::atomic<int32_t> is_indexing_{0};
    std::atomic<int64_t> total_files_{0};
    std::atomic<int64_t> processed_files_{0};
    std::atomic<int64_t> indexing_time_ns_{0};
    mutable std::atomic<int64_t> search_count_{0};
    std::atomic<uint64_t> snapshot_publish_count_{0};
    // Odd while a commit publishes its stores; see read_one_generation.
    std::atomic<uint64_t> publish_seq_{0};
    struct HeldDictionary {
        uint64_t generation;
        std::shared_ptr<const ProjectDictionary> words;
    };
    mutable AtomicSharedPtr<const HeldDictionary> dictionary_;
    mutable std::mutex dictionary_mu_;  // Held while one is made.
    // Content ids an incremental write replaced or removed. Their bytes stay
    // readable until the commit that drops them from the index has
    // published; prune_retired_content() then frees them. Writers only,
    // under bulk_mu_.
    std::vector<FileID> retired_content_ids_;

    // Cancellation. `stop_requested_` is the persistent user-visible
    // signal forwarded into the active `Pipeline`. `active_pipeline_` is
    // a non-owning pointer set while `index_directory` is running so
    // `request_stop()` can forward immediately; protected by
    // `stop_mu_`.
    std::atomic<bool> stop_requested_{false};
    Pipeline* active_pipeline_{nullptr};
    // What the run's pipeline had reached when it was withdrawn, and when:
    // integration and publishing still follow. Guarded by stop_mu_.
    std::optional<IndexingProgressSnapshot> committing_;
    std::chrono::steady_clock::time_point committing_since_{};
    SideEffectAnalyzer* side_effect_sink_{nullptr};
    bool of_the_disk_{true};  // Set before the first generation.
    bool side_effects_missing_{false};  // Guarded by bulk_mu_.
    std::function<void()> post_parse_hook_;
    std::function<void(BuildStep)> build_step_hook_;
    mutable std::mutex stop_mu_;

    std::atomic<bool> incomplete_{false};
    mutable std::mutex build_error_mu_;
    std::string build_error_;  // Guarded by build_error_mu_.
    bool build_failed(std::string reason);  // Always false.

    // Helpers
    void set_bulk_indexing(bool enabled);
    void record_file_in_snapshot(FileSnapshot& next, const std::string& path,
                                 FileID new_id, FileID old_id, bool existed);
    void remove_file_from_indexes(FileID file_id, const std::string& path);

    // Search helpers (in master_index_search.cpp)
    std::string validate_search_input(const std::string& pattern,
                                       SearchOptions& options) const;
    std::string validate_search_components() const;
    /// File ids whose attribute activates the Search capability. O(1) —
    /// returns the snapshot's precomputed set.
    std::vector<FileID> searchable_file_ids() const;

    /// Computes the snapshot's derived views and publishes it. Every
    /// snapshot store goes through here so no publish path can forget one.
    void publish_snapshot(std::shared_ptr<FileSnapshot> snap);

    class CommitBracket;
    class StagedWrite;
    void commit_staged_write(std::shared_ptr<FileSnapshot> work);
    /// Queues a content id to free once the current write has committed.
    void retire_content(FileID id);

    /// Brackets a commit's publishes for read_one_generation.
    void begin_commit() { publish_seq_.fetch_add(1, std::memory_order_seq_cst); }
    void end_commit() { publish_seq_.fetch_add(1, std::memory_order_seq_cst); }

    /// Frees the content of retired_content_ids_. Call after the commit
    /// that stopped referring to them has published.
    void prune_retired_content();

    /// Literal search over `file_snap`'s searchable files, in ascending
    /// FileID order, stopping once options.max_results rows are collected.
    std::vector<SearchResult> execute_search(
        const std::string& pattern,
        const std::shared_ptr<const FileSnapshot>& file_snap,
        const SearchOptions& options) const;
    SearchContext extract_context(FileID file_id, int match_line,
                                  int max_context_lines) const;
};

/// count_lines_with_name for the symbols of one answer: those of one last name
/// share one scan of the index.
class NameLineCounter {
  public:
    explicit NameLineCounter(const MasterIndex& index) : index_(index) {}

    const MasterIndex::NameLines& of(std::string_view symbol_name);

  private:
    const MasterIndex& index_;
    absl::flat_hash_map<std::string, MasterIndex::NameLines> counted_;
};

}  // namespace lci
