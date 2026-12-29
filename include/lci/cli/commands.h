#pragma once

#include <string>
#include <vector>

#include <cstdint>
#include <optional>

#include <lci/config.h>
#include <lci/server/client.h>

namespace lci {
namespace cli {

// -- Global flags captured from CLI11 -----------------------------------------

struct GlobalFlags {
    std::string config_path = ".lci.kdl";
    bool daemon = false;
    std::vector<std::string> include;
    std::vector<std::string> exclude;
    std::string root;
    bool test_run = false;
    // Hidden Go-parity globals — write CPU/memory profiles via gperftools.
    // Empty = disabled. When non-empty without gperftools at build time, the
    // runtime path fails fast with a clear error (Karpathy rule 6).
    std::string profile_cpu_path;
    std::string profile_memory_path;
};

// -- Config loading with CLI overrides ----------------------------------------

/// Loads configuration from disk and applies global flag overrides.
/// Returns an error message on failure (empty on success). When `source` is
/// non-null, it is set to the file the config was actually loaded from
/// (ConfigResult::source) so a caller like `lci config validate` can name it
/// instead of echoing the raw --config flag, which may be empty even when a
/// project .lci.kdl was found and loaded.
std::string load_config_with_overrides(const GlobalFlags& flags, Config& out,
                                        std::string* source = nullptr);

// -- Server management -------------------------------------------------------

/// Builds the argv for spawning a background index server. The invocation's
/// global flags (-c/--config, --include, --exclude) are threaded through so
/// the server indexes with the SAME settings the command-line asked for —
/// dropping them made the server serve a differently-filtered index while
/// the CLI believed its flags applied. A relative -c is made absolute
/// against the cwd (matching load_config_with_overrides) because the spawned
/// server's cwd is not guaranteed to be ours.
std::vector<std::string> build_server_spawn_argv(const std::string& exe,
                                                 const Config& cfg,
                                                 const GlobalFlags& flags);

/// The running server of `root`, or nullptr; starts none. The address derived
/// from a root can be held by the server of another root: that one is never
/// returned, and `neighbour` names the root it serves.
std::unique_ptr<Client> find_server_for_root(const std::string& root,
                                             std::string& address,
                                             std::string& neighbour);

/// What ensure_server_running waits for after it spawns a server.
enum class ServerWait {
    /// The index is built: callers that query the index directly.
    IndexReady,
    /// The socket answers: callers whose requests wait out the index on the
    /// server side (the MCP bridge, whose tool calls block on the server's
    /// readiness gate), so a handshake never waits on the corpus.
    Listening,
};

/// What ensure_server_running does with a running server of another build.
enum class OtherBuild {
    /// Stops it and starts one of this build: a command just typed is the
    /// installed build, and the server is what an upgrade left behind.
    Restart,
    /// Uses it: the MCP bridge can be older than the server it reconnects to.
    Keep,
};

/// Ensures the index server is running, starting it if necessary.
/// Returns a connected Client, or sets error and returns nullptr.
std::unique_ptr<Client> ensure_server_running(
    const Config& cfg, const GlobalFlags& flags, std::string& error,
    ServerWait wait = ServerWait::IndexReady,
    OtherBuild other_build = OtherBuild::Restart);

/// The root as the server at `client` spells it, so the one its paths start
/// with: a command can name it otherwise (`-r .`, a link). `root` if it does
/// not say.
std::string served_root(Client& client, const std::string& root);

/// "unix" (AF_UNIX socket path) or "tcp" (127.0.0.1:<port>, Windows): how a
/// server address from this build is reached.
const char* server_transport();

/// The discovery record for a server that answers at `client`: running,
/// address, transport, root, pid (when registered), version, build_id,
/// stale (build differs from this binary), api_version, ready. Shared by
/// `lci status --json` and `lci server -d --json` so both print one shape
/// (docs/INTEGRATION.md, "Discovery").
nlohmann::json describe_server_endpoint(Client& client,
                                        const std::string& fallback_root);

/// Overload for callers that carry no global flags (spawn gets none).
std::unique_ptr<Client> ensure_server_running(const Config& cfg,
                                              std::string& error);

#ifndef _WIN32
/// Inode identity of a socket path, captured before a stale server is asked
/// to exit. After the exit, the path is unlinked ONLY if the identity still
/// matches: a successor server can bind the same path inside the exit-wait
/// window, and unlinking unconditionally orphaned it (alive, unreachable,
/// holding the start lock).
struct SocketFileIdentity {
    uint64_t dev = 0;
    uint64_t ino = 0;
    bool valid = false;
};
SocketFileIdentity socket_file_identity(const std::string& path);
/// Unlinks `path` only when its current dev+inode still equal `id`. Returns
/// true when the unlink happened.
bool unlink_socket_if_identity(const std::string& path,
                               const SocketFileIdentity& id);
#endif

// -- MCP auto-detection -------------------------------------------------------

/// Returns true if the process should enter MCP mode (piped stdin, env var,
/// or parent process hints).
bool is_mcp_mode();

// -- Subcommand entry points --------------------------------------------------

struct SearchCommandOptions {
    std::string pattern;
    // Optional trailing path args (files or directory prefixes) that scope
    // results, ripgrep `rg pattern [path...]` convention. Empty = whole corpus.
    std::vector<std::string> paths;
    std::string at;  // a commit; empty for the files as they are
    std::string levels;  // of the elements a question in words means
    int max_lines{};
    bool case_insensitive{};
    bool json_output{};
    bool light{};
    bool compact{};
    // --group: per-file grouped output (path once, per-term counts, line
    // list). Serves "which files mention any of these N names".
    bool group{};
    bool use_regex{};
    std::string exclude_pattern;
    std::string include_pattern;
    bool invert_match{};
    std::vector<std::string> extra_patterns;
    bool count_per_file{};
    bool files_only{};
    bool word_boundary{};
    int max_count_per_file{};
    bool include_ids{};
    bool no_ids{};
    bool comments_only{};
    bool code_only{};
    bool strings_only{};
    std::string rank_by;
    std::string context_filter;
    bool template_strings{};
    bool verbose{};
    bool compare_search{};
    std::string cpu_profile_path;
    std::string mem_profile_path;
};

/// Search subcommand. Returns 0 on success, non-zero on error.
int run_search(const GlobalFlags& flags, const SearchCommandOptions& options);

/// grep subcommand. Returns 0 on success, non-zero on error.
///
/// Grep-compatible filter flags (all post-process matches returned by the
/// server; the server itself only honors `case_insensitive`):
///   - `invert_match`     : grep -v, list lines that do NOT match.
///   - `extra_patterns`   : grep -e, OR additional patterns into a single query.
///   - `count_per_file`   : grep -c, emit "path: N" per file.
///   - `files_only`       : grep -l, emit only paths with at least one match.
///   - `max_count_per_file`: grep -m, cap matches per file (0 = unlimited).
///   - `paths`            : trailing file/dir-prefix args scoping results
///                          (ripgrep `rg pattern [path...]`); empty = corpus.
struct GrepCommandOptions {
    std::string pattern;
    // Optional trailing path args (files or directory prefixes) that scope
    // results, ripgrep `rg pattern [path...]` convention. Empty = whole corpus.
    std::vector<std::string> paths;
    int max_results{};
    int context_lines{};
    bool case_insensitive{};
    bool json_output{};
    std::string exclude_pattern;
    std::string include_pattern;
    bool exclude_tests{};
    bool exclude_comments{};
    bool use_regex{};
    bool invert_match{};
    std::vector<std::string> extra_patterns;
    bool count_per_file{};
    bool files_only{};
    int max_count_per_file{};
    bool verbose{};
};

int run_grep(const GlobalFlags& flags, const GrepCommandOptions& options);

/// status subcommand. Returns 0 on success, non-zero on error.
int run_status(const GlobalFlags& flags, bool json_output, bool verbose);

/// server start subcommand. Returns 0 on success, non-zero on error.
///
/// `daemon` requests a forked background process (current-process exits 0
/// after spawn). `foreground` forces in-process operation regardless of
/// daemon and is the default for `lci server` (matches Go cmd/lci/main.go:808
/// `--foreground` default true). When both flags are set, `foreground` wins
/// and a warning is emitted — explicit foreground always overrides daemon
/// for the debug path.
int run_server(const GlobalFlags& flags, bool daemon, bool foreground,
               bool json_output = false);

/// shutdown subcommand. Returns 0 on success, non-zero on error.
int run_shutdown(const GlobalFlags& flags, bool force);

/// servers subcommand: lists every index server this user is running, with the
/// root each one indexes. Without it a stray server is invisible — the socket
/// name hashes the root, so the filesystem cannot answer "what is this?".
/// Returns 0 even when no server is running (an empty fleet is not an error).
int run_servers(bool json_output);

/// The per-user instance registry directory every long-lived server (CLI
/// `lci server` and the MCP-embedded shared server) publishes into, and that
/// `lci servers` / `lci shutdown --all` enumerate. A private 0700 directory —
/// never the shared system temp dir, whose world-writable entries any local
/// user could forge to drive this user's shutdown/eviction machinery.
std::string instance_registry_dir();

/// shutdown --all: stops every index server this user is running, not only the
/// one serving the current root. Returns 0 when all of them stopped (including
/// when there were none), non-zero if any survived.
int run_shutdown_all(bool force);

/// mcp subcommand options.
struct McpOptions {
    /// `--tools a,b,c`: the session lists and calls only these tools. nullopt
    /// (flag absent) serves every tool; an empty value or an unknown name
    /// fails at startup.
    std::optional<std::string> tools;
};

/// MCP server subcommand. Returns 0 on success, non-zero on error.
int run_mcp(const GlobalFlags& flags, const McpOptions& options);

/// def subcommand: find symbol definition. Returns 0 on success, non-zero on error.
int run_def(const GlobalFlags& flags, const std::string& symbol,
            int max_results);

/// refs subcommand: find symbol references. Returns 0 on success, non-zero on error.
/// `show_all` prints the lexical-only (string/comment/docstring) matches in a
/// separate tail section; without it those matches are suppressed behind a
/// counted summary line so real code references surface first.
/// `count_only` prints a single integer (code refs; with `show_all` code +
/// lexical) — agents were piping refs output through `grep -c` for this.
/// `terse` emits one `path:line` per reference with no context text.
/// `max_results` caps how many references the server returns; when the cap
/// is hit the output says so — a full page must never read as a total.
int run_refs(const GlobalFlags& flags, const std::string& symbol,
             bool json_output, bool show_all, bool count_only = false,
             bool terse = false, int max_results = 100);

/// callers subcommand: resolved callers-of table for a symbol, grouped by
/// enclosing caller. Confirmed (resolved-target) callers only; dynamic and
/// unresolved call sites print in their own labeled sections, never mixed
/// in. `max_callers` caps the caller groups; output marks truncation.
int run_callers(const GlobalFlags& flags, const std::string& symbol,
                bool json_output, int max_callers = 50);

// -- refs ranking -------------------------------------------------------------

/// Split of `lci refs` results into real code references vs lexical-only noise.
/// `code` holds matches in code context (imports, calls, decorators, attribute
/// accesses, plain identifiers); `lexical` holds matches whose column falls
/// inside a string literal or comment (docstrings, inline comments, string
/// constants). Each group preserves its original relative order.
struct PartitionedReferences {
    std::vector<ReferenceLocation> code;
    std::vector<ReferenceLocation> lexical;
};

/// Partitions `refs` into code-context and lexical-only groups using the
/// per-line/column classifiers `match_is_in_string_literal` /
/// `match_is_in_comment` (the same predicates `lci search --code-only` uses).
/// Each `ReferenceLocation::context` is the exact source line at the match and
/// `column` the 0-based match column (the one column contract,
/// include/lci/cli/column.h). A ref whose line text is empty cannot be
/// classified and is kept as code-context (never silently hidden). Used to keep
/// real references above natural-language "deprecated"-style docstring noise for
/// common-word symbol names.
PartitionedReferences partition_references(
    const std::vector<ReferenceLocation>& refs);

/// Given a file's source `lines`, returns a per-line mask (index = line - 1)
/// flagging each line that BEGINS inside an open Python triple-quoted string
/// (`"""`/`'''`) — i.e. the interior lines of a multi-line docstring. These are
/// the natural-language matches (e.g. reStructuredText `.. deprecated::` notes)
/// that the single-line `ast_filters` classifiers cannot see, because the
/// opening quote is on an earlier line. Used by `partition_references` to keep
/// docstring prose from outranking real code references.
std::vector<bool> python_docstring_line_mask(
    const std::vector<std::string>& lines);

/// tree subcommand: display call hierarchy. Returns 0 on success, non-zero on error.
int run_tree(const GlobalFlags& flags, const std::string& function_name,
             int max_depth, bool show_lines, bool compact, bool json_output,
             bool agent_mode, bool metrics, const std::string& exclude_pattern);

/// list subcommand: list indexed files. Returns 0 on success, non-zero on error.
int run_list(const GlobalFlags& flags, bool verbose, bool left_out);

/// config init subcommand. Returns 0 on success, non-zero on error.
int run_config_init(const GlobalFlags& flags, const std::string& format,
                    const std::string& output, bool force, bool minimal);

/// config show subcommand. Returns 0 on success, non-zero on error.
int run_config_show(const GlobalFlags& flags, const std::string& format);

/// config validate subcommand. Returns 0 on success, non-zero on error.
int run_config_validate(const GlobalFlags& flags);

/// git-analyze subcommand. Returns 0 on success, non-zero on error.
int run_git_analyze(const GlobalFlags& flags, const std::string& scope,
                    const std::string& base_ref, const std::string& target_ref,
                    const std::vector<std::string>& focus, double threshold,
                    int max_findings, bool json_output);

/// symbols subcommand. Returns 0 on success, non-zero on error.
int run_symbols(const GlobalFlags& flags, const std::string& kind,
                bool exported, const std::string& file,
                const std::string& name, const std::string& receiver,
                int min_complexity, int max_complexity,
                const std::string& sort, int max_results,
                const std::string& levels, bool json_output);

/// inspect subcommand. Returns 0 on success, non-zero on error.
int run_inspect(const GlobalFlags& flags, const std::string& name,
                const std::string& type, const std::string& file,
                const std::string& levels, bool json_output);

/// browse subcommand. Returns 0 on success, non-zero on error.
int run_browse(const GlobalFlags& flags, const std::string& file_path,
               const std::string& at,
               const std::string& kind, bool exported,
               const std::string& sort, int max_results, bool show_locals,
               bool show_imports, bool show_stats, const std::string& levels,
               bool json_output);

/// dict subcommand. Returns 0 when the project has a word or an element for it.
int run_dict(const GlobalFlags& flags, const std::string& question,
             int max_elements, const std::string& at, const std::string& levels,
             bool json_output);

/// name-check subcommand. Returns 0 without a finding, 1 with one, 2 on error.
int run_name_check(const GlobalFlags& flags, const std::string& name,
                   const std::string& kind, const std::string& file,
                   int max_elements, const std::string& levels,
                   bool json_output);

/// show subcommand. Returns 0 when every target named something.
int run_show(const GlobalFlags& flags, const std::vector<std::string>& targets,
             int max_lines, const std::string& at, const std::string& levels,
             bool json_output);

/// changed subcommand. Returns 0 on success, non-zero on error.
int run_changed(const GlobalFlags& flags, const std::string& range,
                bool json_output);

// -- context save/load --------------------------------------------------------

/// Save a context manifest through the index server's MCP `context` tool.
/// `ref_json` holds raw compact reference objects (authoritative, passed
/// through verbatim) and `ref_shorthand` holds `path:symbol:role` values
/// accepted only in their unambiguous three-field form. `output` is the
/// manifest path, resolved and confined under the project root by the server.
struct ContextSaveOptions {
    std::string task;
    std::vector<std::string> ref_json;
    std::vector<std::string> ref_shorthand;
    std::string output;
};

/// Load (hydrate) a context manifest through the index server's MCP
/// `context` tool. `max_tokens` is the approximate budget; unresolved refs
/// are a successful structured response while malformed input or a transport
/// failure is non-zero.
struct ContextLoadOptions {
    std::string path;
    int max_tokens = 8000;
};

/// context save subcommand. Returns 0 on success, non-zero on error.
int run_context_save(const GlobalFlags& flags,
                     const ContextSaveOptions& options);

/// context load subcommand. Returns 0 on success, non-zero on error.
int run_context_load(const GlobalFlags& flags,
                     const ContextLoadOptions& options);

/// debug info subcommand. Returns 0 on success, non-zero on error.
/// `incremental` switches to incremental-index introspection (matches Go's
/// `--incremental`/`--inc` flag). When true, the output's "Incremental Mode"
/// header is set to true and the file listing is filtered to files that
/// changed (added/modified/removed) relative to the persisted snapshot
/// manifest at `<root>/.lci/debug-snapshot.json`; the manifest is then
/// refreshed to the current on-disk state. The first-ever incremental run
/// (no prior manifest) establishes the baseline and reports every file as
/// new. The default (non-incremental) invocation is a pure read and does not
/// touch the snapshot.
int run_debug_info(const GlobalFlags& flags, bool verbose, bool incremental);

/// debug validate subcommand. Returns 0 on success, non-zero on error.
/// `incremental` runs incremental-mode consistency checks (matches Go).
int run_debug_validate(const GlobalFlags& flags, bool incremental);

/// debug export subcommand. Returns 0 on success, non-zero on error.
/// `incremental` exports the incremental-index delta instead of the full
/// snapshot (matches Go).
int run_debug_export(const GlobalFlags& flags, const std::string& output,
                     bool verbose, bool incremental);

// -- debug memprofile ---------------------------------------------------------

/// A file is flagged when its post-integration RSS delta exceeds BOTH
/// `flag_floor_mb` (absolute, filters allocator noise) and
/// `flag_ratio * file_size` (relative, catches amplification).
struct MemprofileOptions {
    double flag_ratio = 4.0;
    int flag_floor_mb = 8;
    int top = 20;
};

/// debug memprofile subcommand: indexes the project one file at a time on a
/// single thread through the real processing path (parse + extract +
/// integrate), sampling process RSS around each file. Streams flagged files
/// to stdout as they are found; ends with phase deltas (bulk-window close,
/// cross-file reference resolution), the top-N offenders, and the total
/// RSS-growth : corpus-size ratio. Linux-only (reads /proc/self/status).
/// Returns 0 on success, non-zero on error.
int run_debug_memprofile(const GlobalFlags& flags,
                         const MemprofileOptions& opts);

/// update subcommand: self-update the lci binary from the latest GitHub
/// release. `check_only` reports current vs latest without writing; `force`
/// reinstalls even when already current; `version` (empty = latest) pins a
/// specific release tag. Returns 0 on success, non-zero on error.
int run_update(bool check_only, bool force, const std::string& version);

// -- def zero-result diagnosis helpers ----------------------------------------

/// Returns true if `line` is an import statement that brings `symbol` into
/// scope. Recognizes Python (`import x`, `from mod import x`), JS/TS
/// (`import ... from`, `require(...)`), and Go-style import lines. Used by
/// run_def to distinguish an external-dependency symbol (imported, not
/// defined in-repo) from an indexing gap or a typo when a definition lookup
/// returns nothing.
bool line_imports_symbol(std::string_view line, std::string_view symbol);

/// Extracts the module a `from <module> import ...` line pulls from, e.g.
/// "joblib" from "from joblib import effective_n_jobs". Returns "" when the
/// line is not a `from ... import` statement (plain `import x`, JS, etc.),
/// in which case callers fall back to printing the import line verbatim.
std::string import_module_of(std::string_view line);

// -- Formatting helpers -------------------------------------------------------

std::string format_bytes(int64_t bytes);
std::string format_milliseconds(int64_t ms);
std::string format_seconds(double seconds);

}  // namespace cli
}  // namespace lci
