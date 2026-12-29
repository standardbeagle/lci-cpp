#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include <lci/config.h>
#include <lci/path_classifier.h>
#include <lci/config/gitignore.h>
#include <lci/indexing/binary_detector.h>
#include <lci/indexing/pipeline_types.h>

namespace lci {

/// A file or folder that a rule keeps out of the index.
struct LeftOutPath {
    std::string path;  // relative to the root; a folder ends in '/'
    std::string_view reason;
};

/// Outcome of a scan, including how the corpus budget was applied.
struct ScanResult {
    std::vector<FileTask> tasks;
    /// Files dropped by the "reduced" overflow policy (0 when within budget).
    int skipped_files{};
    int64_t skipped_bytes{};
    /// Non-empty when the "reject" overflow policy tripped; tasks is empty.
    std::string error;
    /// Files and directories that could not be read (forward-slash paths):
    /// their absence from `tasks` does not mean that they are gone.
    std::vector<std::string> unreadable;
    /// What a rule kept out, sorted by path. A folder stands for all in it.
    std::vector<LeftOutPath> left_out;
    /// Directories the scan read, and those the search for nested .gitignore
    /// files read when the scanner was made. Counts, so that a test can tell
    /// a pruned tree from a walked one without timing either.
    int dirs_walked{};
    int gitignore_dirs_walked{};
};

/// True when `path` may enter the index: it exists, it resolves to a location
/// under the canonical `root`, and — unless `follow_symlinks` — no component
/// below `root` is a symlink. Without this a committed symlink such as
/// `notes.txt -> ~/.ssh/id_rsa` put the target's bytes behind search and MCP.
/// One realpath per call: the bulk scanner calls it only for symlink entries
/// (everything else under a non-symlink directory is inside by construction);
/// the incremental write paths call it once per file.
bool path_admissible_for_index(const std::filesystem::path& path,
                               const std::filesystem::path& root,
                               bool follow_symlinks);

/// Traverses directories to discover source files for indexing.
///
/// Respects .gitignore patterns, detects binary files, handles symlink
/// cycles, and supports glob-based inclusion/exclusion filters.
class FileScanner {
  public:
    explicit FileScanner(const Config& config);

    /// Scans the project root and returns indexable file tasks, budgeted by
    /// index.max_total_size_mb / index.max_file_count in priority order:
    /// the highest-priority files fill the budget first. Past the budget,
    /// index.overflow_policy decides: "reduced" truncates and reports the
    /// skip counts; "reject" returns an error and no tasks.
    ///
    /// apply_budget=false skips the budget entirely — for callers that
    /// stream from disk per file (grep full-scan) where a partial file list
    /// would silently hide matches and memory is not at stake.
    ScanResult scan(bool apply_budget = true) const;

    /// Leaves of a list of files, by paths relative to the root and sizes,
    /// what scan() would return if they were the files on the disk.
    void admit(ScanResult& listed) const;

    /// Moves the files with binary content from the tasks to left_out. The
    /// index drops them when it loads them; a scan alone reads no content.
    void leave_out_binary_content(ScanResult& result) const;

    /// Simple glob match supporting `*`, `**`, and `?` patterns.
    ///
    /// **Path contract:** `path` must be **relative-to-project-root**.
    /// Pattern semantics:
    ///   - `?`  matches any single non-`/` character
    ///   - `*`  matches zero or more non-`/` characters (component-local)
    ///   - `**` matches zero or more characters across `/` boundaries
    ///   - all other characters are literals
    ///
    /// Passing an absolute path produces over-matching for patterns
    /// anchored with `**/` because the leading prefix (e.g. `/tmp/...`)
    /// is treated as a prefix component. All callers in this codebase
    /// pass relative paths; new callers must do the same.
    static bool match_glob(std::string_view pattern, std::string_view path);

    /// True when a scan never descends into the directory at `rel_dir`
    /// (repo-relative): a hidden directory no include names, a gitignored
    /// one, or one an exclude pattern matches — as a path, or as a
    /// directory whose whole contents a trailing `/**` or `/*` covers
    /// (`**/node_modules/**` prunes `node_modules`). The watcher asks this same
    /// question, so incremental updates cannot admit what a scan prunes.
    bool directory_pruned(std::string_view rel_dir) const;

    /// True when a scan descends into the directory at `rel_dir`: neither
    /// it nor any ancestor is pruned.
    bool directory_admitted(std::string_view rel_dir) const;

    /// True when a scan would index the regular file at `path` /
    /// `rel_path`, size aside: no ancestor directory is pruned and the file
    /// rules (binary extension, gitignore, exclude/include, attributes) pass.
    /// The scan itself checks ancestors as it descends; this is the
    /// single-path form for event-driven callers.
    bool file_admitted(const std::filesystem::path& path,
                       std::string_view rel_path) const;

    /// True when a .gitignore in `rel_dir` or below it is among the rules.
    bool has_ignore_rules_from(std::string_view rel_dir) const {
        return gitignore_parser_.has_patterns_from(rel_dir);
    }

  private:
    /// The attribute set in force (shipped ruleset + this project's
    /// `attributes` block). The Index capability decides whether a scanned
    /// file is offered to the pipeline at all.
    std::string attr_error_;
    PathAttrRegistry attr_registry_;
    PathClassifier attr_classifier_;
    const Config& config_;
    BinaryDetector binary_detector_;
    GitignoreParser gitignore_parser_;
    /// A glob plus its longest literal (wildcard-free) run. Any path the
    /// glob matches must contain the literal verbatim, so a cheap
    /// `find` rejects most candidates before the backtracking matcher runs
    /// — match_glob_at alone was 25% of scan CPU on a 55k-file corpus.
    struct CompiledGlob {
        std::string pattern;
        std::string literal;
    };
    std::vector<CompiledGlob> exclusions_;
    std::vector<CompiledGlob> inclusions_;

    static CompiledGlob compile_glob(std::string pattern);
    static bool matches_compiled(const CompiledGlob& glob,
                                 std::string_view rel_path);

    /// Recursively walks a directory, tracking visited inodes for cycle
    /// detection. `rel_prefix` is the directory's repo-relative path (""
    /// at the root): child paths are derived by appending the entry name,
    /// NOT via std::filesystem::relative — fs::relative canonicalizes both
    /// sides with a readlink per path component, which was 39% of scan
    /// wall on a 55k-file corpus.
    void walk_directory(const std::filesystem::path& dir,
                        const std::string& rel_prefix,
                        absl::flat_hash_set<uint64_t>& visited_inodes,
                        ScanResult& out) const;

    /// The rule that keeps a folder or file out; empty when none does. The
    /// file form does not look at the folders above it.
    std::string_view directory_left_out_by(std::string_view rel_dir) const;
    std::string_view file_left_out_by(const std::filesystem::path& path,
                                      std::string_view rel_path) const;

    /// Returns true if the path matches any exclusion pattern.
    bool should_exclude(std::string_view rel_path) const;

    /// Returns true if the path matches an inclusion pattern (or no inclusions set).
    bool should_include(std::string_view rel_path) const;

    /// True when a hidden directory (dotfile-style, name starts with '.')
    /// is explicitly named by a configured include pattern, so the
    /// unconditional hidden-dir skip in walk_directory should not apply to
    /// it. "Explicitly named" means the pattern text mentions the
    /// directory itself (its rel_path or bare name) — the default
    /// wildcard-all case (no include patterns configured) must NOT count,
    /// or every hidden directory would reappear with no config at all.
    bool hidden_path_explicitly_included(std::string_view rel_path,
                                         std::string_view dirname) const;

    /// Sorts the tasks and cuts them to the budget; see scan().
    void spend_budget(ScanResult& result, bool apply_budget) const;

    /// Assigns a processing priority based on file extension.
    static int get_file_priority(std::string_view path);

    /// Detects the language from a file extension.
    static std::string detect_language(std::string_view path);

};

}  // namespace lci
