#include "commit_indexes.h"

#include <algorithm>
#include <utility>
#include <vector>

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
    std::string commit;
    if (!git.get_commit_hash(ref + "^{commit}", commit)) {
        error = "git knows no commit " + ref;
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(mu_);
    const auto known = std::find_if(
        recent_.begin(), recent_.end(),
        [&](const auto& kept) { return kept->commit == commit; });
    if (known != recent_.end()) {
        recent_.splice(recent_.begin(), recent_, known);
        return recent_.front();
    }

    const std::string directory =
        place->directory == "." ? std::string() : place->directory;
    std::vector<git::CommitFile> files;
    if (!git::list_commit_files(git, commit, directory, files)) {
        error = "git cannot list the files of " + ref +
                (directory.empty() ? "" : " in " + directory);
        return nullptr;
    }
    auto made = std::make_shared<CommitIndex>(live_.config());
    made->commit = commit;
    const auto read = [&](const MasterIndex::WantsFile& wanted,
                          const MasterIndex::TakesFile& take) {
        std::erase_if(files, [&](const git::CommitFile& file) {
            return !wanted(file.path, file.size);
        });
        return git::read_commit_files(
            git, files, [&](const git::CommitFile& file, std::string_view text) {
                take(file.path, text);
            });
    };
    if (!made->index.index_contents(live_, read, error)) return nullptr;
    recent_.push_front(made);
    if (recent_.size() > kKept) recent_.pop_back();
    return made;
}

std::shared_ptr<CommitIndex> CommitIndexes::at_fork(const std::string& base,
                                                    const std::string& head,
                                                    std::string& error) {
    const std::string other = head.empty() ? "HEAD" : head;
    git::Provider git;
    std::string commit;
    if (!git::is_safe_ref(base) || !git::is_safe_ref(other) ||
        !git::Provider::create(live_.config().project.root, git) ||
        !git.run_git({"merge-base", base, other}, commit)) {
        error = "git knows no common ancestor of " + base + " and " + other;
        return nullptr;
    }
    return at(commit.substr(0, commit.find('\n')), error);
}

}  // namespace lci
