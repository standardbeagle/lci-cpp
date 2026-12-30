#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <lci/config.h>
#include <lci/git/worktree.h>

namespace lci::cli {

struct GlobalFlags;

/// The index servers of one process: one for each worktree of a repository
/// that somebody asks about, on a socket of its own and with a life of its
/// own. The index of a later one starts from that of an earlier one, so it
/// costs only what differs between the two.
class IndexHost {
  public:
    IndexHost();
    ~IndexHost();
    IndexHost(const IndexHost&) = delete;
    IndexHost& operator=(const IndexHost&) = delete;

    /// The process exits when the last server has ended. That one keeps its
    /// address until then, so `lci shutdown` returns when the process is gone.
    /// Set before add().
    void process_ends_with_last() { process_ends_with_last_ = true; }

    /// Starts to serve cfg.project.root. The first one decides the
    /// repository; only other worktrees of it can follow. Returns why not, or
    /// nothing when the server listens.
    std::string add(const Config& cfg) { return add(cfg, nullptr); }

    /// Clears away the servers that have stopped, and stops the one used
    /// least recently while the process holds more memory than it may. Waits
    /// for none of them: one can be busy for long, and the others go on. False
    /// when none is left; nothing can be added from then on.
    bool tend();

    /// Stops them all.
    void stop();

  private:
    class ServedRoot;

    /// POST /worktree to `asked`: `add` for the root and flags in `request`.
    std::string add_requested(const std::string& request,
                              const ServedRoot* asked);
    /// `asked` is the one whose request this answers, if any.
    std::string add(const Config& cfg, const ServedRoot* asked);
    /// The root to give up for the process to keep within its memory.
    std::shared_ptr<ServedRoot> too_much_for_memory();
    std::mutex mu_;  // Guards all below, and lets one server start at a time.
    std::vector<std::shared_ptr<ServedRoot>> served_;
    std::optional<git::RepositoryPlace> place_;
    bool closed_{};
    bool process_ends_with_last_{};
    /// How many of them are not being stopped. Read by the end that a forced
    /// shutdown sets itself, which can outlive this.
    std::shared_ptr<std::atomic<int>> running_ =
        std::make_shared<std::atomic<int>>(0);
    std::chrono::steady_clock::time_point memory_checked_{};
};

/// Asks a server process that runs for another worktree of the repository to
/// serve this root too. False when there is none that does.
bool join_index_host(const Config& cfg, const GlobalFlags& flags);

}  // namespace lci::cli
