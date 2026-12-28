#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <lci/git/provider.h>

namespace lci::git {

/// A regular file of a commit.
struct CommitFile {
    std::string path;  // relative to the directory that was asked for
    std::string blob;  // its object id
    int64_t size{};
};

/// The files that `commit` has in `directory` ("" for all of it), without
/// symbolic links and submodules. False with the reason when git cannot say, and for a
/// partial clone that lacks some: git would download them one by one.
bool list_commit_files(const Provider& git, const std::string& commit,
                       const std::string& directory,
                       std::vector<CommitFile>& out,
                       std::string& error);

/// Hands the bytes of every file to `take`, out of git's objects and not from
/// the disk. False when git did not give exactly those bytes, or `take` says
/// to stop.
bool read_commit_files(
    const Provider& git, const std::vector<CommitFile>& files,
    const std::function<bool(const CommitFile&, std::string_view)>& take);

}  // namespace lci::git
