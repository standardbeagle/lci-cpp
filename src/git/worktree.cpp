#include <lci/git/worktree.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace lci::git {

namespace fs = std::filesystem;

namespace {

std::string first_line(const fs::path& file) {
    std::ifstream in(file);
    std::string line;
    std::getline(in, line);
    if (line.ends_with('\r')) line.pop_back();
    return line;
}

/// The git directory behind a worktree's `.git`: that directory itself, or
/// the one that a linked worktree's `.git` file names.
fs::path git_dir_of(const fs::path& dot_git) {
    std::error_code ec;
    if (fs::is_directory(dot_git, ec)) return dot_git;
    constexpr std::string_view kKey = "gitdir: ";
    const std::string line = first_line(dot_git);
    if (!line.starts_with(kKey)) return {};
    // An absolute path stays as it is.
    return dot_git.parent_path() / line.substr(kKey.size());
}

}  // namespace

std::optional<RepositoryPlace> place_in_repository(const std::string& path) {
    std::error_code ec;
    const fs::path directory = fs::canonical(path, ec);
    if (ec) return std::nullopt;
    for (fs::path top = directory;; top = top.parent_path()) {
        if (fs::exists(top / ".git", ec)) {
            fs::path git_dir = git_dir_of(top / ".git");
            if (git_dir.empty()) return std::nullopt;
            if (const std::string shared = first_line(git_dir / "commondir");
                !shared.empty()) {
                git_dir /= shared;
            }
            git_dir = fs::canonical(git_dir, ec);
            if (ec) return std::nullopt;
            return RepositoryPlace{
                git_dir.generic_string(),
                directory.lexically_relative(top).generic_string()};
        }
        if (top == top.parent_path()) return std::nullopt;
    }
}

}  // namespace lci::git
