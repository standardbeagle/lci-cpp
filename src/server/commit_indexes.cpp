#include "commit_indexes.h"

#include <algorithm>
#include <utility>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/container/flat_hash_map.h>

#include <lci/git/commit_files.h>
#include <lci/git/provider.h>
#include <lci/git/worktree.h>

namespace lci {

std::shared_ptr<CommitIndex> CommitIndexes::at(const std::string& ref,
                                               std::string& error) {
    const std::string& root = live_.config().project.root;
    git::Provider git;
    const auto place = git::place_in_repository(root);
    if (!place || !git::Provider::create(root, git)) {
        error = "the project root is in no git repository";
        return nullptr;
    }
    git.forbid_downloads();
    std::string commit;
    if (!git.get_commit_hash(ref + "^{commit}", commit)) {
        error = "git knows no commit " + ref;
        return nullptr;
    }

    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
        if (closed_) {
            error = "the server is shutting down";
            return nullptr;
        }
        const auto known = std::find_if(
            recent_.begin(), recent_.end(),
            [&](const auto& kept) { return kept->commit == commit; });
        if (known != recent_.end()) {
            recent_.splice(recent_.begin(), recent_, known);
            return recent_.front();
        }
        if (making_ == nullptr) break;
        if (waiting_ == kMayWait) {
            error = "the server is busy with other commits; try again";
            return nullptr;
        }
        ++waiting_;
        changed_.wait(lock, [&] { return closed_ || making_ == nullptr; });
        --waiting_;
    }
    const auto made = std::make_shared<CommitIndex>(live_.config());
    made->commit = commit;
    making_ = made;
    lock.unlock();

    bool done = false;
    const absl::Cleanup end = [&] {
        lock.lock();
        making_ = nullptr;
        if (done && !closed_) {
            recent_.push_front(made);
            if (recent_.size() > kKept) recent_.pop_back();
        }
        lock.unlock();
        changed_.notify_all();
    };
    if (making_hook_) making_hook_();

    // One that stops needs none of the work below, which can take long.
    const auto stopped = [&] {
        if (!made->index.stop_requested()) return false;
        error = "the server is shutting down";
        return true;
    };
    if (stopped()) return nullptr;
    std::vector<git::CommitFile> there;
    if (!git::list_commit_files(
            git, commit, place->directory == "." ? "" : place->directory, there,
            error)) {
        return nullptr;
    }
    if (stopped()) return nullptr;
    ScanResult listed;
    absl::flat_hash_map<std::string, git::CommitFile> by_path;
    for (auto& file : there) {
        FileTask task;
        task.path = file.path;
        task.size = file.size;
        listed.tasks.push_back(std::move(task));
        by_path.emplace(file.path, std::move(file));
    }
    const auto read = [&](const std::vector<FileTask>& admitted,
                          const MasterIndex::TakesFile& take) {
        std::vector<git::CommitFile> files;
        files.reserve(admitted.size());
        for (const FileTask& task : admitted) {
            files.push_back(by_path.at(task.path));
        }
        return git::read_commit_files(
            git, files, [&](const git::CommitFile& file, std::string_view text) {
                return take(file.path, text);
            });
    };
    done = made->index.index_contents(live_, std::move(listed), read, error);
    return done ? made : nullptr;
}

void CommitIndexes::close() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        closed_ = true;
        if (making_ != nullptr) making_->index.request_stop();
    }
    changed_.notify_all();
}

void CommitIndexes::open() {
    std::lock_guard<std::mutex> lock(mu_);
    closed_ = false;
}

void CommitIndexes::forget() {
    std::list<std::shared_ptr<CommitIndex>> old;
    std::lock_guard<std::mutex> lock(mu_);
    old.swap(recent_);
}

std::shared_ptr<CommitIndex> CommitIndexes::at_fork(const std::string& base,
                                                    const std::string& head,
                                                    std::string& error) {
    git::Provider git;
    std::string commit;
    if (!git::is_safe_ref(base) || !git::is_safe_ref(head) ||
        !git::Provider::create(live_.config().project.root, git)) {
        error = "git knows no common ancestor of " + base + " and " + head;
        return nullptr;
    }
    git.forbid_downloads();
    if (!git.run_git({"merge-base", base, head}, commit)) {
        error = "git knows no common ancestor of " + base + " and " + head;
        return nullptr;
    }
    return at(commit.substr(0, commit.find('\n')), error);
}

}  // namespace lci
