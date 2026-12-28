#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include <lci/core/file_content_store.h>
#include <lci/core/reference_tracker.h>
#include <lci/scope.h>
#include <lci/search/search_options.h>
#include <lci/semantic/synonym_table.h>

namespace lci {

class MasterIndex;
struct FileSnapshot;

/// Process-wide default synonym table (built-in dev-verb set). Backs the
/// SearchEngine constructor default so call sites that don't wire a Config
/// (tests, older indexers) still get built-in synonyms.
const SynonymTable& default_synonym_table();

// -- Rich-search helpers (pure, hot-path-safe) --------------------------------

/// Returns true when pattern contains regex syntax (Go looksLikeRegex parity).
bool looks_like_regex(std::string_view pattern);

/// Root-relative view of an absolute indexed path; returns `abs` unchanged
/// when it does not live under `root`. Shared by the engine's path-scope
/// filter and the MCP handlers' root-relative output.
std::string_view relative_to_root(std::string_view abs, std::string_view root);

/// Splits whitespace-separated tokens into out. Allocates only string slots.
void split_on_spaces(std::string_view input, std::vector<std::string>& out);

/// Expands a single pattern into [pattern, words…>2 chars] for multi-word
/// queries. Single-word patterns return one-element vector.
std::vector<std::string> expand_pattern_semantic(std::string_view pattern);

struct SearchPatternMetadata {
    bool case_insensitive{false};
    bool synonym{false};
};

/// A scored match before its SearchResult is materialized. `path` is a view
/// into the query's pinned file snapshot, which outlives the whole search, so
/// the engine never copies a path or match string for a row it will discard
/// (Karpathy rule 2). Byte offsets let `match_text` and context be built only
/// for the rows that survive global selection.
struct CandidateRow {
    FileID file_id{};
    std::string_view path;
    int line{};
    int column{};
    int match_start{};
    int match_end{};
    double score{};
    bool from_synonym{false};
};

/// Maximum number of patterns expand_pattern_semantic may emit once synonyms
/// are injected. Group sizes are ~3-5, so single-word queries stay well under;
/// the cap only bites on multi-word queries (design §4). No silent unbounded
/// growth (Karpathy rule 6).
inline constexpr std::size_t kMaxSynonymExpansion = 16;

/// Synonym-aware expansion. Starts from the word-split set (original pattern
/// first, then >2-char split words), then appends synonyms_of() for each
/// retained word, deduped against what's already present. `metadata` is
/// resized to match the returned vector. Split terms and synonyms are matched
/// case-insensitively because they represent concepts rather than literal
/// spellings; synonym provenance remains explicit for ranking. Total output
/// is capped at kMaxSynonymExpansion.
std::vector<std::string> expand_pattern_semantic(std::string_view pattern,
                                                 const SynonymTable& table,
                                                 std::vector<SearchPatternMetadata>& metadata);

/// True when one identifier in `line` contains every query term as a distinct
/// camelCase, PascalCase, or snake_case component.
bool identifier_contains_all_terms(
    std::string_view line, const std::vector<std::string>& terms);

// -- Context extractor --------------------------------------------------------

/// Extracts context around search matches with block awareness.
class ContextExtractor {
  public:
    explicit ContextExtractor(const FileContentStore& store,
                              int default_context_lines = kDefaultContextLines);

    /// Extracts context around a match line with default options.
    ///
    /// `content` is the file's bytes when the caller already holds them.
    /// Pass it whenever possible: it skips a redundant store read on the hot
    /// path, and it is the ONLY way to get context for a file whose bytes
    /// were LRU-evicted from the store but which is still a search candidate
    /// (SearchEngine::process_file reloads such a file into a request-local
    /// buffer). Left empty, every helper below falls back to the store and an
    /// evicted file silently yields an empty context block.
    SearchContext extract(FileID file_id,
                          const std::vector<BlockBoundary>& blocks,
                          int match_line,
                          int max_context_lines,
                          std::string_view content = {}) const;

    /// Extracts block-aware context using block boundaries.
    SearchContext extract_block_context(
        FileID file_id,
        const std::vector<BlockBoundary>& blocks,
        int match_line,
        std::string_view content = {}) const;

    /// Extracts function context with padding around match.
    SearchContext extract_function_context(
        FileID file_id,
        const std::vector<BlockBoundary>& blocks,
        int match_line,
        int max_context_lines,
        std::string_view content = {}) const;

    /// The window of extract() without blocks, for a match whose byte offset
    /// is known. It reads only the lines it returns; counting lines from the
    /// top for every match of a file is quadratic in the matches.
    static SearchContext extract_lines_at(std::string_view content,
                                          size_t match_offset, int match_line,
                                          int num_lines);

  private:
    const FileContentStore& store_;
    int default_context_lines_;

    /// Extracts simple line-range context.
    SearchContext extract_line_context(FileID file_id,
                                       int match_line,
                                       int num_lines,
                                       std::string_view content = {}) const;

    /// Returns `content` when non-empty, otherwise the store's copy.
    std::string_view resolve_content(FileID file_id,
                                     std::string_view content) const;

    /// Splits content into lines.
    std::vector<std::string_view> split_lines(std::string_view content) const;

    /// Finds the start of a function including leading comments.
    int find_function_start(const std::vector<std::string_view>& lines,
                            int block_start) const;
};

// -- Search engine ------------------------------------------------------------

/// Orchestrates trigram + symbol search with ranking and scoring.
/// (file id, line) of each navigable definition of a bare-identifier query.
using DefinitionSites = absl::flat_hash_set<std::pair<uint64_t, int>>;

class SearchEngine {
  public:
    explicit SearchEngine(MasterIndex& index,
                          const SynonymTable& synonyms = default_synonym_table());

    /// Searches for a pattern across all indexed files. When `stats` is
    /// non-null it receives the true pre-truncation match count and the
    /// directory histogram (SearchStats) — the result vector itself is
    /// still capped at options.max_results.
    std::vector<SearchResult> search(const std::string& pattern,
                                     const SearchOptions& options,
                                     SearchStats* stats = nullptr) const;

    /// Multi-pattern search (OR-merge + dedup + per-file coverage boost).
    /// Mirrors Go's searchAndDeduplicate (handlers.go:1372). Each pattern is
    /// run with the same SearchOptions; results keyed by file+line.
    /// Score boost: +0.15 per additional matching pattern, cap +0.5.
    std::vector<SearchResult> search(const std::vector<std::string>& patterns,
                                     const SearchOptions& options,
                                     SearchStats* stats = nullptr) const;

    /// Multi-pattern search with per-pattern matching metadata. Semantic split
    /// terms and synonyms match case-insensitively; synonym provenance remains
    /// separate so ranking can still prefer words supplied by the caller.
    std::vector<SearchResult> search(const std::vector<std::string>& patterns,
                                     const std::vector<SearchPatternMetadata>& metadata,
                                     const SearchOptions& options,
                                     SearchStats* stats = nullptr) const;

    /// The synonym table this engine expands queries against.
    const SynonymTable& synonyms() const { return synonyms_; }

  private:
    MasterIndex& index_;
    const SynonymTable& synonyms_;

    /// The single-pattern search against whatever generation it reads;
    /// search() runs it inside MasterIndex::read_one_generation.
    std::vector<SearchResult> search_one_generation(
        const std::string& pattern, const SearchOptions& options,
        SearchStats* stats) const;
    ContextExtractor context_extractor_;

    /// Finds literal matches in file content.
    std::vector<SearchMatch> find_matches(
        std::string_view content,
        std::string_view pattern,
        const SearchOptions& options) const;

    /// Scores a result for ranking. File-type boost plus pattern complexity
    /// over a fixed base; no symbol dimension (see kNonSymbolPenalty).
    double score_result(const SearchResult& result,
                        std::string_view pattern) const;

    /// Processes a single file for matches. `snap` is the query's pinned file
    /// snapshot, used to resolve the path once (no per-match re-fetch). At most
    /// `per_file_cap` candidate rows (the ones that can survive the global
    /// top-`per_file_cap` selection) are appended to `out`; the return value is
    /// the total number of matching rows found in the file, including those not
    /// retained, so the caller can report the true count and directory
    /// histogram. `per_file_cap <= 0` retains every match. `path` is the
    /// file's pinned path view, stored in each CandidateRow. `type_filter`,
    /// when non-null, drops every line whose symbol fails
    /// `options.symbol_types` BEFORE it is counted or competes for a retained
    /// slot, so neither the count nor the cap sees excluded rows.
    /// `definition_sites` (file id, line) rows carry kDefinitionBonus in the
    /// quality they compete for the per-file slots with, so a definition is
    /// never dropped before its bonus ranks it.
    int process_file(FileID file_id,
                     std::string_view path,
                     std::string_view pattern,
                     const SearchOptions& options,
                     int per_file_cap,
                     std::vector<CandidateRow>& out,
                     const FileSnapshot& snap,
                     const ReferenceTracker::Snapshot* type_filter,
                     const DefinitionSites& definition_sites) const;
};

/// The search behind the MCP `search` tool, for every way in: the patterns of
/// `options.pattern_list`, else plain words with their split terms and
/// synonyms (`options.semantic`), else the pattern as it is. A pattern that
/// looks like a regular expression and finds fewer than `options.max_results`
/// is tried as one too. Without an engine it reads `index` and leaves the
/// totals in `stats` to the caller.
std::vector<SearchResult> search_words(const SearchEngine* engine,
                                       const MasterIndex& index,
                                       const std::string& pattern,
                                       const SearchOptions& options,
                                       SearchStats& stats);

// -- Search coordinator -------------------------------------------------------

/// Deduplicates and merges results from multiple search methods.
class SearchCoordinator {
  public:
    /// Deduplicates results that refer to the same file+line.
    /// Keeps the result with the highest score.
    static std::vector<SearchResult> deduplicate(
        std::vector<SearchResult> results);

    /// Merges two result sets, deduplicating overlaps.
    static std::vector<SearchResult> merge(
        std::vector<SearchResult> a,
        std::vector<SearchResult> b);

    /// Sorts results by score (descending), then path, then line.
    static void rank(std::vector<SearchResult>& results);

    /// Removes repeat paths from a ranked path list, keeping each path's
    /// first (best-ranked) appearance and the list's order.
    ///
    /// Results are ordered by SCORE, so rows for one file are interleaved
    /// with rows for others. Callers that compared each path against only the
    /// PREVIOUS one therefore emitted a path once per run of its rows and
    /// over-counted the distinct files.
    static std::vector<std::string> unique_paths(
        std::vector<std::string> paths);
};

}  // namespace lci
