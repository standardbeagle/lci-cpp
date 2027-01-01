#pragma once

// What the files of MasterIndex share: the guards of a build and of an
// incremental write, and how a source file is read.

#include <lci/indexing/master_index.h>

#include <exception>
#include <memory>
#include <string>
#include <utility>

namespace lci {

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

/// Reads all of `path` into `out`. False when it cannot be read.
bool read_file_bytes(const std::string& path, std::string& out);

}  // namespace lci
