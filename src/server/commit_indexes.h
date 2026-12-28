#pragma once

#include <list>
#include <memory>
#include <mutex>
#include <string>

#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>

namespace lci {

/// The code of one commit. Read-only once made.
struct CommitIndex {
    explicit CommitIndex(const Config& config) : index(config), engine(index) {}

    std::string commit;
    MasterIndex index;
    SearchEngine engine;
};

/// Indexes of commits, each made on first use from the live index: it shares
/// everything but the files that differ. Keeps the last few.
class CommitIndexes {
  public:
    explicit CommitIndexes(MasterIndex& live) : live_(live) {}

    /// The index of the commit that `ref` names now. Null with the reason.
    /// One is made at a time, and only requests for a commit wait for it.
    std::shared_ptr<CommitIndex> at(const std::string& ref, std::string& error);
    /// The index of the commit where `head` ("" for HEAD) left `base`.
    std::shared_ptr<CommitIndex> at_fork(const std::string& base,
                                         const std::string& head,
                                         std::string& error);

  private:
    static constexpr size_t kKept = 4;

    MasterIndex& live_;
    std::mutex mu_;
    std::list<std::shared_ptr<CommitIndex>> recent_;  // the last used first
};

}  // namespace lci
