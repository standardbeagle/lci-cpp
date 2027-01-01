#include "master_index_internal.h"

#include <lci/core/line_endings.h>

#include <absl/container/flat_hash_set.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

namespace lci {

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

}  // namespace lci
