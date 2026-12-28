#pragma once

#include <condition_variable>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>

namespace lci {

/// The code of one commit. Read-only once made.
struct CommitIndex {
    explicit CommitIndex(const Config& config) : index(config), engine(index) {}

    std::string commit;
    MasterIndex index;
    SearchEngine engine;
    /// Directories below the root that are submodules. Their files are in no
    /// commit of this repository.
    std::vector<std::string> submodules;
};

/// Indexes of commits, each made on first use from the live index: it shares
/// everything but the files that differ. Keeps the last few.
class CommitIndexes {
  public:
    explicit CommitIndexes(MasterIndex& live) : live_(live) {}

    /// The index of the commit that `ref` names now. Null with the reason.
    /// One is made at a time; a commit that is here is answered meanwhile.
    std::shared_ptr<CommitIndex> at(const std::string& ref, std::string& error);
    /// The index of the commit where `head` left `base`.
    std::shared_ptr<CommitIndex> at_fork(const std::string& base,
                                         const std::string& head,
                                         std::string& error);

    /// From now on, until open(), nothing is made: what is being made ends
    /// early, and nobody waits any more.
    void close();
    void open();
    /// Gives up the memory of the kept ones. Requests that read one finish.
    void forget();

    /// Test seam: runs while an index is being made, before its files are read.
    void set_making_hook(std::function<void()> hook) {
        making_hook_ = std::move(hook);
    }

  private:
    static constexpr size_t kKept = 4;
    /// Each one that waits holds a worker of the server.
    static constexpr int kMayWait = 8;

    MasterIndex& live_;
    std::mutex mu_;  // held for the list and the flags, never during the work
    std::condition_variable changed_;
    std::list<std::shared_ptr<CommitIndex>> recent_;  // the last used first
    std::shared_ptr<CommitIndex> making_;
    int waiting_{};
    bool closed_{};
    std::function<void()> making_hook_;
};

}  // namespace lci
