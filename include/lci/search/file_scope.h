#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <re2/re2.h>

#include <lci/search/search_options.h>

namespace lci {

/// A path of a request as it is below the root: `./src/`, `src\\` and
/// `<root>/src` are `src`; `.` and the root are empty, which means all.
std::string plain_scope(std::string scope, std::string_view root);

/// The files a search is about: the path, filter, include and exclude options
/// of a request, read once so that each file costs no allocation. Keeps views
/// into the options and the root.
class FileScope {
  public:
    FileScope(const SearchOptions& options, std::string_view root);

    /// Why an include or exclude pattern is no regular expression. Such a
    /// request has to fail: without its filter it would search more than was
    /// asked for.
    const std::string& error() const { return error_; }
    /// Whether the file with this indexed path belongs to it.
    bool has(std::string_view path) const;

  private:
    const SearchOptions& options_;
    std::string_view root_;
    std::string scope_;  // The one path scope, without its spellings.
    bool scope_is_glob_;
    std::vector<std::string> scopes_;
    std::string error_;  // Before the two that it is about.
    std::unique_ptr<RE2> include_;
    std::unique_ptr<RE2> exclude_;
};

}  // namespace lci
