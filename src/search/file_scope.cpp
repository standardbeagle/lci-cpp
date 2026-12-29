#include <lci/search/file_scope.h>

#include <algorithm>

#include <lci/indexing/pipeline_scanner.h>
#include <lci/search/search_engine.h>

namespace lci {

namespace {

/// True when the root-relative path falls inside the requested scope.
/// Non-glob scope = directory prefix; glob scope = FileScanner::match_glob.
bool path_in_scope(std::string_view rel, std::string_view scope,
                   bool scope_is_glob) {
    if (scope_is_glob) return FileScanner::match_glob(scope, rel);
    if (rel.size() == scope.size()) return rel == scope;
    return rel.size() > scope.size() &&
           rel.substr(0, scope.size()) == scope && rel[scope.size()] == '/';
}

/// `./src/`, `src\\` and `<root>/src` are `src`; `.` and the root are all.
std::string plain_scope(std::string scope, std::string_view root) {
    std::replace(scope.begin(), scope.end(), '\\', '/');
    while (scope.size() > 1 && scope.ends_with('/')) scope.pop_back();
    while (root.size() > 1 && (root.ends_with('/') || root.ends_with('\\'))) {
        root.remove_suffix(1);
    }
    if (scope == root) return {};
    scope = std::string(relative_to_root(scope, root));
    while (scope.starts_with("./")) {
        scope.erase(0, std::min(scope.find_first_not_of('/', 1), scope.size()));
    }
    return scope == "." ? std::string{} : scope;
}

std::unique_ptr<RE2> compiled(const std::string& pattern, const char* option,
                              std::string& error) {
    if (pattern.empty()) return nullptr;
    RE2::Options quiet(RE2::Quiet);
    quiet.set_log_errors(false);
    auto regex = std::make_unique<RE2>(pattern, quiet);
    if (regex->ok()) return regex;
    error = std::string("invalid ") + option + " regex '" + pattern +
            "': " + regex->error();
    return nullptr;
}

}  // namespace

FileScope::FileScope(const SearchOptions& options, std::string_view root)
    : options_(options),
      root_(root),
      scope_(plain_scope(options.path_scope, root)),
      scope_is_glob_(scope_.find_first_of("*?") != std::string::npos),
      include_(compiled(options.include_pattern, "include_pattern", error_)) {
    if (error_.empty()) {
        exclude_ = compiled(options.exclude_pattern, "exclude_pattern", error_);
    }
    scopes_.reserve(options.path_scopes.size());
    for (const auto& path : options.path_scopes) {
        std::string scope = plain_scope(path, root);
        if (scope.empty()) {  // All of it, whatever the others say.
            scopes_.clear();
            break;
        }
        scopes_.push_back(std::move(scope));
    }
}

bool FileScope::has(std::string_view path) const {
    if (!scope_.empty() || !scopes_.empty() ||
        !options_.filter_globs.empty()) {
        const std::string_view rel = relative_to_root(path, root_);
        if (!scope_.empty() && !path_in_scope(rel, scope_, scope_is_glob_)) {
            return false;
        }
        // Several paths, and several globs, each mean any of them.
        if (!scopes_.empty() &&
            std::none_of(scopes_.begin(), scopes_.end(),
                         [&](std::string_view scope) {
                             return path_in_scope(rel, scope, false);
                         })) {
            return false;
        }
        const auto& globs = options_.filter_globs;
        if (!globs.empty() &&
            std::none_of(globs.begin(), globs.end(), [&](const auto& glob) {
                return FileScanner::match_glob(glob, rel);
            })) {
            return false;
        }
    }
    if (include_ && !RE2::PartialMatch(path, *include_)) return false;
    return !(exclude_ && RE2::PartialMatch(path, *exclude_));
}

}  // namespace lci
