#include "master_index_internal.h"

#include <lci/language_map.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string_view>

namespace lci {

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
/// Same cap policy as the pipeline worker (pipeline_processor.cpp);
/// see postings_token_cap for the ceiling rationale.
size_t data_cap(const Config& cfg, std::string_view path,
                std::string_view content) {
    return postings_token_cap(language_info_for_path(path).is_code,
                              has_high_entropy_section(content),
                              cfg.index.data_file_token_cap);
}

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

}  // namespace lci
