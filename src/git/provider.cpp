#include <lci/git/provider.h>

#include <lci/core/subprocess.h>

#include <charconv>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace lci {
namespace git {

namespace {

/// Splits a string by newlines, skipping empty lines.
void split_lines(std::string_view input, std::vector<std::string_view>& lines) {
    size_t start = 0;
    while (start < input.size()) {
        size_t end = input.find('\n', start);
        if (end == std::string_view::npos) end = input.size();
        auto line = input.substr(start, end - start);
        if (!line.empty()) lines.push_back(line);
        start = end + 1;
    }
}

/// Splits a line by whitespace into fields.
void split_fields(std::string_view line, std::vector<std::string_view>& fields) {
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= line.size()) break;
        size_t start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t') ++i;
        fields.push_back(line.substr(start, i - start));
    }
}

}  // namespace

bool is_safe_ref(std::string_view ref) {
    // An argument ends at a NUL, and with it a "^{commit}" put after it.
    return !ref.empty() && ref.front() != '-' &&
           ref.find('\0') == ref.npos;
}

bool Provider::run_git(const std::vector<std::string>& args,
                       std::string& out,
                       const subprocess::CaptureLimits& limits) const {
    // No shell: args go to git verbatim (subprocess::run_capture), so
    // `--format=%H|%an|%at` needs no quoting and cannot be injected. Values
    // that came from the caller still have to be screened with is_safe_ref
    // and terminated with `--` at each call site — argv exec stops SHELL
    // injection, not GIT option injection.
    std::vector<std::string> argv;
    argv.reserve(args.size() + 13);
    argv.emplace_back("git");
    if (!downloads_) {
        // The general rule gives way to one that the user set for a protocol.
        for (const char* rule :
             {"protocol.allow=never", "protocol.file.allow=never",
              "protocol.git.allow=never", "protocol.http.allow=never",
              "protocol.https.allow=never", "protocol.ssh.allow=never"}) {
            argv.emplace_back("-c");
            argv.emplace_back(rule);
        }
    }
    argv.insert(argv.end(), args.begin(), args.end());
    return subprocess::run_capture(argv, repo_root_, out, limits);
}

bool Provider::create(std::string_view repo_root, Provider& out) {
    std::error_code ec;
    auto abs_root = std::filesystem::absolute(std::string(repo_root), ec);
    if (ec) return false;

    Provider tmp;
    tmp.repo_root_ = abs_root.string();

    std::string git_root;
    if (!tmp.run_git({"rev-parse", "--show-toplevel"}, git_root)) return false;

    // Trim trailing whitespace
    while (!git_root.empty() && (git_root.back() == '\n' || git_root.back() == '\r')) {
        git_root.pop_back();
    }

    tmp.repo_root_ = std::move(git_root);
    out = std::move(tmp);
    return true;
}

bool Provider::tracks_any(std::string_view dir) const {
    // Path relative to the repo root: ls-files scopes to the pathspec. An
    // absolute pathspec works too, but relative keeps the output independent
    // of where the checkout lives. Canonicalize first: repo_root_ comes from
    // rev-parse with symlinks resolved (macOS temp dirs: /var/folders ->
    // /private/var/folders), so an unresolved `dir` spelling would produce a
    // ../.. chain pathspec that scopes to nothing.
    std::error_code ec;
    auto canon_dir = std::filesystem::weakly_canonical(std::string(dir), ec);
    if (ec) canon_dir = std::string(dir);
    auto rel = std::filesystem::relative(canon_dir, repo_root_, ec);
    std::string spec = ec ? std::string(dir) : rel.string();
    if (spec.empty() || spec == ".") spec = ".";
    std::string out;
    if (!run_git({"ls-files", "--", spec}, out)) return false;
    return out.find_first_not_of(" \t\r\n") != std::string::npos;
}

bool Provider::is_git_repo() const {
    auto git_dir = std::filesystem::path(repo_root_) / ".git";
    return std::filesystem::is_directory(git_dir);
}

bool Provider::get_changed_files(const AnalysisParams& params,
                                 std::vector<ChangedFile>& out) const {
    switch (params.scope) {
        case AnalysisScope::Staged: return get_staged_files(out);
        case AnalysisScope::WIP: return get_wip_files(out);
        case AnalysisScope::Commit: return get_commit_files(params.base_ref, out);
        case AnalysisScope::Range:
            return get_range_files(params.base_ref, params.target_ref, out);
    }
    return false;
}

bool Provider::get_staged_files(std::vector<ChangedFile>& out) const {
    std::string output;
    if (!run_git({"diff", "--cached", "--name-status", "--no-renames", "-z",
                  "--"},
                 output)) {
        return false;
    }
    return parse_name_status(output, out);
}

bool Provider::get_wip_files(std::vector<ChangedFile>& out) const {
    std::string output;
    if (!run_git({"diff", "HEAD", "--name-status", "--no-renames", "-z", "--"},
                 output)) {
        // If HEAD doesn't exist (new repo), fall back to staged
        return get_staged_files(out);
    }
    return parse_name_status(output, out);
}

bool Provider::get_commit_files(std::string_view commit_ref,
                                std::vector<ChangedFile>& out) const {
    std::string ref(commit_ref);
    if (ref.empty()) ref = "HEAD";
    if (!is_safe_ref(ref)) return false;

    // diff-tree prints nothing for a merge unless told which diff to show.
    // First-parent matches the old side the analyzer reads (`<ref>^`).
    std::string output;
    if (!run_git({"diff-tree", "--diff-merges=first-parent", "--root",
                  "--no-commit-id", "--name-status", "-z", "-r", ref, "--"},
                 output)) {
        return false;
    }
    return parse_name_status(output, out);
}

bool Provider::get_range_files(std::string_view base_ref, std::string_view target_ref,
                               std::vector<ChangedFile>& out) const {
    if (base_ref.empty()) return false;
    std::string target(target_ref);
    if (target.empty()) target = "HEAD";
    if (!is_safe_ref(base_ref) || !is_safe_ref(target)) return false;

    std::string range_spec = std::string(base_ref) + ".." + target;
    std::string output;
    if (!run_git({"diff", "--name-status", "--no-renames", "-z", range_spec,
                  "--"},
                 output)) {
        return false;
    }
    return parse_name_status(output, out);
}

bool parse_name_status(std::string_view output,
                       std::vector<ChangedFile>& out) {
    // Consumes `--name-status -z`: every field is its own NUL-terminated
    // record, so a path is taken verbatim however it is spelled. The previous
    // line-and-whitespace split truncated "src/my file.go" at the space, and
    // never unquoted the C-style quoting git applies to non-ASCII names under
    // the default core.quotePath — both of which dropped real changed files
    // from the analysis. `-z` sidesteps quoting entirely: git emits raw bytes.
    size_t pos = 0;
    auto next_field = [&](std::string_view& field) {
        if (pos >= output.size()) return false;
        size_t end = output.find('\0', pos);
        if (end == std::string_view::npos) end = output.size();
        field = output.substr(pos, end - pos);
        pos = end + 1;
        return true;
    };

    std::string_view status;
    while (next_field(status)) {
        if (status.empty()) continue;

        std::string_view path;
        if (!next_field(path)) break;

        ChangedFile file;
        if (status[0] == 'R' || status[0] == 'C') {
            // Rename/copy emits source and destination as two more fields.
            std::string_view dest;
            if (!next_field(dest)) break;
            file.old_path = std::string(path);
            file.path = std::string(dest);
        } else {
            file.path = std::string(path);
        }
        file.status = parse_status(status);
        out.push_back(std::move(file));
    }

    return true;
}

FileChangeStatus parse_status(std::string_view status) {
    if (status.empty()) return FileChangeStatus::Modified;
    switch (status[0]) {
        case 'A': return FileChangeStatus::Added;
        case 'D': return FileChangeStatus::Deleted;
        case 'M': return FileChangeStatus::Modified;
        case 'R': return FileChangeStatus::Renamed;
        case 'C': return FileChangeStatus::Copied;
        default: return FileChangeStatus::Modified;
    }
}

bool Provider::get_file_content(std::string_view ref, std::string_view path,
                                std::string& out) const {
    if (ref.empty() || ref == "WORKING") {
        namespace fs = std::filesystem;
        auto full_path = fs::path(repo_root_) / std::string(path);
        // Confine WORKING reads to the repository. Without this, a
        // caller-supplied "../..."-style path (or an absolute one) read any
        // file the process can — the git-ref paths never had this hole
        // because git itself resolves "<ref>:<path>" inside the repo.
        // weakly_canonical also resolves symlinks, so a link pointing out
        // of the repo is refused too.
        std::error_code ec;
        auto canon = fs::weakly_canonical(full_path, ec);
        if (ec) return false;
        auto root = fs::weakly_canonical(repo_root_, ec);
        if (ec) return false;
        auto rel = canon.lexically_relative(root);
        if (rel.empty() || *rel.begin() == "..") return false;
        std::ifstream ifs(canon, std::ios::binary);
        if (!ifs) return false;
        std::ostringstream ss;
        ss << ifs.rdbuf();
        out = ss.str();
        return true;
    }

    if (ref == "STAGED" || ref == "INDEX") {
        return get_staged_content(path, out);
    }

    if (!is_safe_ref(ref)) return false;
    std::string spec = std::string(ref) + ":" + std::string(path);
    return run_git({"show", spec, "--"}, out);
}

bool Provider::get_staged_content(std::string_view path, std::string& out) const {
    std::string spec = ":" + std::string(path);
    return run_git({"show", spec, "--"}, out);
}

bool Provider::get_changed_scope(const AnalysisParams& params,
                                 ScopeSet& out) const {
    // Porcelain `git diff` (Staged/WIP/Range) honours the repo's
    // diff.external and color.diff=always even into a pipe; either one
    // replaces the unified diff this parser reads. It also runs textconv
    // filters, whose output renumbers the hunks against text the index
    // never parsed. --no-ext-diff, --no-color and --no-textconv pin the
    // plumbing format diff-tree already emits.
    std::vector<std::string> args;
    switch (params.scope) {
        case AnalysisScope::Staged:
            args = {"diff", "--cached", "-U0", "--no-renames",
                    "--no-prefix", "--no-ext-diff", "--no-color", "--no-textconv", "--"};
            break;
        case AnalysisScope::WIP:
            args = {"diff", "HEAD", "-U0", "--no-renames", "--no-prefix",
                    "--no-ext-diff", "--no-color", "--no-textconv", "--"};
            break;
        case AnalysisScope::Commit: {
            std::string ref = params.base_ref;
            if (ref.empty()) ref = "HEAD";
            if (!is_safe_ref(ref)) return false;
            args = {"diff-tree", "--diff-merges=first-parent", "--root",
                    "--no-commit-id", "-U0", "--no-renames", "--no-prefix",
                    "-r", "-p", ref, "--"};
            break;
        }
        case AnalysisScope::Range: {
            if (params.base_ref.empty()) return false;
            std::string target = params.target_ref;
            if (target.empty()) target = "HEAD";
            if (!is_safe_ref(params.base_ref) || !is_safe_ref(target))
                return false;
            std::string range_spec = params.base_ref + ".." + target;
            args = {"diff", "-U0", "--no-renames", "--no-prefix",
                    "--no-ext-diff", "--no-color", "--no-textconv", range_spec, "--"};
            break;
        }
    }
    std::string output;
    if (!run_git(args, output)) return false;
    out = scope_from_unified_diff(output);
    return true;
}

bool Provider::get_diff_stats(const AnalysisParams& params, DiffStats& out) const {
    std::vector<std::string> args;

    switch (params.scope) {
        case AnalysisScope::Staged:
            args = {"diff", "--cached", "--numstat", "--"};
            break;
        case AnalysisScope::WIP:
            args = {"diff", "HEAD", "--numstat", "--"};
            break;
        case AnalysisScope::Commit: {
            std::string ref = params.base_ref;
            if (ref.empty()) ref = "HEAD";
            if (!is_safe_ref(ref)) return false;
            args = {"diff-tree", "--diff-merges=first-parent", "--root",
                    "--no-commit-id", "--numstat", "-r", ref, "--"};
            break;
        }
        case AnalysisScope::Range: {
            if (params.base_ref.empty()) return false;
            std::string target = params.target_ref;
            if (target.empty()) target = "HEAD";
            if (!is_safe_ref(params.base_ref) || !is_safe_ref(target))
                return false;
            std::string range_spec = params.base_ref + ".." + target;
            args = {"diff", "--numstat", range_spec, "--"};
            break;
        }
    }

    std::string output;
    if (!run_git(args, output)) return false;
    return parse_numstat(output, out);
}

bool Provider::parse_numstat(std::string_view output, DiffStats& out) const {
    out = DiffStats{};
    std::vector<std::string_view> lines;
    split_lines(output, lines);

    for (const auto& line : lines) {
        std::vector<std::string_view> parts;
        split_fields(line, parts);
        if (parts.size() < 3) continue;

        int added = 0;
        int deleted = 0;
        // Binary files show '-' for stats
        if (parts[0] != "-") {
            auto r1 = std::from_chars(parts[0].data(), parts[0].data() + parts[0].size(), added);
            if (r1.ec != std::errc{}) added = 0;
        }
        if (parts[1] != "-") {
            auto r2 = std::from_chars(parts[1].data(), parts[1].data() + parts[1].size(), deleted);
            if (r2.ec != std::errc{}) deleted = 0;
        }

        out.total_added += added;
        out.total_deleted += deleted;

        if (added > 0 && deleted == 0) {
            out.files_added++;
        } else if (added == 0 && deleted > 0) {
            out.files_deleted++;
        } else {
            out.files_modified++;
        }
    }

    return true;
}

bool Provider::get_base_ref(const AnalysisParams& params, std::string& out) const {
    switch (params.scope) {
        case AnalysisScope::Staged:
        case AnalysisScope::WIP:
            out = "HEAD";
            return true;
        case AnalysisScope::Commit: {
            std::string ref = params.base_ref;
            if (ref.empty()) ref = "HEAD";
            return get_parent_commit(ref, out);
        }
        case AnalysisScope::Range:
            if (params.base_ref.empty()) return false;
            out = params.base_ref;
            return true;
    }
    out = "HEAD";
    return true;
}

bool Provider::get_parent_commit(std::string_view commit, std::string& out) const {
    if (!is_safe_ref(commit)) return false;

    // Verify the commit itself resolves BEFORE reading a failure on
    // "<commit>^" as "this is the first commit". Treating any rev-parse
    // failure as a root commit meant a typo'd ref, an unreadable object
    // store, or a missing git binary all silently diffed against the empty
    // tree — so the entire repository looked like it had just been added,
    // and the caller got a plausible report instead of an error.
    std::string resolved;
    if (!run_git({"rev-parse", "--verify", "--quiet",
                  std::string(commit) + "^{commit}"},
                 resolved)) {
        return false;
    }

    std::string parent;
    if (!run_git({"rev-parse", "--verify", "--quiet",
                  std::string(commit) + "^^{commit}"},
                 parent)) {
        // The commit resolves but has no parent: a genuine root commit.
        // Diff against the empty tree — whose object id depends on the
        // repo's object format, so ask git instead of hardcoding the
        // SHA-1 id (which does not exist in a SHA-256 repository).
        if (!run_git({"hash-object", "-t", "tree", "/dev/null"}, out)) {
            return false;
        }
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
            out.pop_back();
        }
        return true;
    }

    out = std::move(parent);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return true;
}

std::string Provider::get_target_ref(const AnalysisParams& params) const {
    switch (params.scope) {
        case AnalysisScope::Staged: return "STAGED";
        case AnalysisScope::WIP: return "WORKING";
        case AnalysisScope::Commit:
            return params.base_ref.empty() ? "HEAD" : params.base_ref;
        case AnalysisScope::Range:
            return params.target_ref.empty() ? "HEAD" : params.target_ref;
    }
    return "HEAD";
}

bool Provider::list_all_files(std::vector<std::string>& out) const {
    // -z: NUL-terminated raw path bytes. Without it, a newline in a file
    // name split into two bogus entries and core.quotePath C-quoted any
    // non-ASCII name into a string that matches nothing on disk.
    std::string output;
    if (!run_git({"ls-files", "-z", "--"}, output)) return false;

    size_t pos = 0;
    while (pos < output.size()) {
        size_t end = output.find('\0', pos);
        if (end == std::string::npos) end = output.size();
        if (end > pos) out.emplace_back(output.substr(pos, end - pos));
        pos = end + 1;
    }
    return true;
}

bool Provider::get_current_branch(std::string& out) const {
    if (!run_git({"rev-parse", "--abbrev-ref", "HEAD"}, out)) return false;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return true;
}

bool Provider::get_commit_hash(std::string_view ref, std::string& out) const {
    if (!is_safe_ref(ref)) return false;
    if (!run_git({"rev-parse", "--verify", "--quiet", std::string(ref)}, out))
        return false;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return true;
}

}  // namespace git
}  // namespace lci
