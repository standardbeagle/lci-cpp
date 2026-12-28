#pragma once

#include <optional>
#include <string>

namespace lci::git {

/// Where a directory is in a repository. Two worktrees give the same answer
/// for the same directory of theirs.
struct RepositoryPlace {
    /// The git directory that all worktrees of the repository share.
    std::string repository;
    /// The directory, relative to the top of its worktree.
    std::string directory;

    bool operator==(const RepositoryPlace&) const = default;
};

/// Reads git's own files; runs no git. Nothing outside a repository.
std::optional<RepositoryPlace> place_in_repository(const std::string& path);

}  // namespace lci::git
