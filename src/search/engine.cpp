#include <lci/search/file_scope.h>
#include <lci/search/search_engine.h>
#include <lci/search/symbol_type_alias.h>

#include <lci/core/reference_tracker.h>
#include <lci/core/text.h>
#include <lci/indexing/master_index.h>
#include <lci/indexing/pipeline_scanner.h>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <re2/re2.h>

#include <algorithm>
#include <cctype>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace lci {

namespace {

/// Cuts `ranked` to `max` rows shared between the patterns: each place goes to
/// the pattern with the fewest rows so far (the earlier one on a tie), for its
/// best row not yet taken, so a pattern with few rows leaves its places to the
/// others. `matched_by[i]` names the patterns of `ranked[i]`; a row counts for
/// each of them. The rows kept stay in rank order.
void share_places_between_patterns(
    std::vector<SearchResult>& ranked,
    const std::vector<std::vector<size_t>>& matched_by,
    size_t pattern_count, size_t max) {
    if (ranked.size() <= max) return;
    std::vector<std::vector<size_t>> rows_of(pattern_count);
    for (size_t row = 0; row < matched_by.size(); ++row) {
        for (size_t p : matched_by[row]) rows_of[p].push_back(row);
    }

    std::vector<size_t> next(pattern_count, 0);
    std::vector<size_t> places(pattern_count, 0);
    std::vector<char> taken(ranked.size(), 0);
    for (size_t n = 0; n < max; ++n) {
        size_t neediest = pattern_count;
        for (size_t p = 0; p < pattern_count; ++p) {
            while (next[p] < rows_of[p].size() && taken[rows_of[p][next[p]]]) {
                ++next[p];
            }
            if (next[p] == rows_of[p].size()) continue;
            if (neediest == pattern_count || places[p] < places[neediest]) {
                neediest = p;
            }
        }
        // Every row has a pattern and more than `max` rows exist, so one of
        // the patterns always has a row left.
        const size_t row = rows_of[neediest][next[neediest]];
        taken[row] = 1;
        for (size_t p : matched_by[row]) ++places[p];
    }

    size_t kept = 0;
    for (size_t row = 0; row < ranked.size(); ++row) {
        if (!taken[row]) continue;
        if (kept != row) ranked[kept] = std::move(ranked[row]);
        ++kept;
    }
    ranked.resize(kept);
}

/// Symbol kinds a `search X` caller means when they ask for "the definition of
/// X": a thing with a body or a type, navigable via def/refs/get_context.
/// Variables, fields, constants and members are excluded: a line that merely
/// declares `const dialog = 1` is not the definition a caller chases, and
/// boosting it would let a data declaration outrank an identifier that
/// carries the whole query (SearchEngineRanking.IdentifierCoverage*).
bool is_navigable_definition(SymbolType t) {
    switch (t) {
        case SymbolType::Function:
        case SymbolType::Method:
        case SymbolType::Constructor:
        case SymbolType::Class:
        case SymbolType::Struct:
        case SymbolType::Interface:
        case SymbolType::Trait:
        case SymbolType::Impl:
        case SymbolType::Enum:
        case SymbolType::Record:
        case SymbolType::Type:
        case SymbolType::Module:
        case SymbolType::Namespace:
        case SymbolType::Object:
        case SymbolType::Companion:
        case SymbolType::Extension:
        case SymbolType::Delegate:
        case SymbolType::Operator:
            return true;
        default:
            return false;
    }
}

}  // namespace

static std::string_view line_at_1_based(std::string_view content, int line) {
    if (line < 1) return {};
    size_t start = 0;
    for (int current = 1; current < line; ++current) {
        start = content.find('\n', start);
        if (start == std::string_view::npos) return {};
        ++start;
    }
    size_t end = content.find('\n', start);
    if (end == std::string_view::npos) end = content.size();
    if (end > start && content[end - 1] == '\r') --end;
    return content.substr(start, end - start);
}


// -- SearchEngine -------------------------------------------------------------

SearchEngine::SearchEngine(MasterIndex& index, const SynonymTable& synonyms)
    : index_(index),
      synonyms_(synonyms),
      context_extractor_(index.file_content_store()) {}

// Root-relative view of an absolute indexed path. Returns `abs` unchanged
// when it does not live under `root`.
//
// The two sides reach here in different spellings on Windows: indexed paths
// are generic (the scanner stores generic_string()), while `root` carries
// whatever the platform handed us — config.project.root from a CLI arg, or a
// caller pasting "C:\repo\internal" back out of another tool. A byte-equal
// prefix compare then misses and every path stays absolute, which silently
// broke directory scopes, hidden-file detection and glob filters. Compare
// separator-insensitively so a native root still strips a generic path.
std::string_view relative_to_root(std::string_view abs, std::string_view root) {
    auto sep = [](char c) { return c == '/' || c == '\\'; };
    while (root.size() > 1 && sep(root.back())) root.remove_suffix(1);
    if (root.empty() || abs.size() <= root.size()) return abs;
    for (size_t i = 0; i < root.size(); ++i) {
        if (abs[i] == root[i]) continue;
        if (!sep(abs[i]) || !sep(root[i])) return abs;
    }
    if (!sep(abs[root.size()])) return abs;
    return abs.substr(root.size() + 1);
}

namespace {

/// Top-level directory of a root-relative path ("." for root files).
std::string_view top_level_dir(std::string_view rel) {
    auto slash = rel.find('/');
    return slash == std::string_view::npos ? std::string_view(".")
                                           : rel.substr(0, slash);
}

/// Builds SearchStats.dir_counts: top-level-dir histogram over the full
/// pre-truncation result set. Deterministic order: count desc, then name.
void fill_dir_counts(const std::vector<SearchResult>& results,
                     std::string_view root, SearchStats& stats) {
    absl::flat_hash_map<std::string, int> counts;
    for (const auto& r : results) {
        ++counts[std::string(top_level_dir(relative_to_root(r.path, root)))];
    }
    stats.dir_counts.assign(counts.begin(), counts.end());
    std::sort(stats.dir_counts.begin(), stats.dir_counts.end(),
              [](const auto& a, const auto& b) {
                  if (a.second != b.second) return a.second > b.second;
                  return a.first < b.first;
              });
}

/// The total order SearchCoordinator::rank emits, expressed as a strict
/// "a comes before b" predicate over CandidateRows. match_text is not compared:
/// two rows equal on (synonym, score, path, line, column) are the same match,
/// and it is restored as the final tie-break when rows are materialized.
bool candidate_before(const CandidateRow& a, const CandidateRow& b) {
    if (a.from_synonym != b.from_synonym) return !a.from_synonym;
    if (a.score != b.score) return a.score > b.score;
    if (a.path != b.path) return a.path < b.path;
    if (a.line != b.line) return a.line < b.line;
    return a.column < b.column;
}

/// Bounded rank-preserving collector for the single-pattern search path.
///
/// The collection cap used to be applied in FileID order BEFORE scoring, so a
/// globally best-ranked match in a later-scanned file was never collected and
/// the reported totals/dirs described only that prefix (MCP-2). Selecting the
/// true top-K requires scoring every match, but not RETAINING every match:
/// process_file offers each scored match here and only the K best survive. K is
/// the output cap, and because no single file can contribute more than K rows
/// to a K-row answer, retaining the global top-K is exact. Only lightweight
/// CandidateRows are held -- no path or match string is copied for a row the
/// collector discards (Karpathy rule 2) -- and only the survivors are turned
/// into SearchResults.
struct BoundedTopK {
    size_t cap{0};  // 0 = retain everything (unbounded output).
    std::vector<CandidateRow> heap;  // min-heap under `candidate_before`.

    explicit BoundedTopK(size_t k) : cap(k) {
        if (cap > 0) heap.reserve(cap);
    }

    void offer(CandidateRow row) {
        if (cap == 0) {
            heap.push_back(row);
            return;
        }
        if (heap.size() < cap) {
            heap.push_back(row);
            std::push_heap(heap.begin(), heap.end(), candidate_before);
            return;
        }
        // Full: replace the current worst only when this row beats it.
        if (candidate_before(row, heap.front())) {
            std::pop_heap(heap.begin(), heap.end(), candidate_before);
            heap.back() = row;
            std::push_heap(heap.begin(), heap.end(), candidate_before);
        }
    }

    /// Returns the retained rows in rank order.
    std::vector<CandidateRow> take_sorted() {
        std::sort(heap.begin(), heap.end(), candidate_before);
        return std::move(heap);
    }
};

/// Accumulates the top-level-directory histogram incrementally, over every
/// match seen (not just the retained rows), so dirs is the full-match-set
/// histogram the tool description promises.
struct DirHistogram {
    absl::flat_hash_map<std::string, int> counts;
    void add(std::string_view root_relative_path, int n = 1) {
        counts[std::string(top_level_dir(root_relative_path))] += n;
    }
    void fill(SearchStats& stats) const {
        stats.dir_counts.assign(counts.begin(), counts.end());
        std::sort(stats.dir_counts.begin(), stats.dir_counts.end(),
                  [](const auto& a, const auto& b) {
                      if (a.second != b.second) return a.second > b.second;
                      return a.first < b.first;
                  });
    }
};

}  // namespace

std::vector<SearchResult> SearchEngine::search(
    const std::string& pattern, const SearchOptions& options,
    SearchStats* stats) const {
    // Every store the search reads comes from one index generation: a run
    // that overlapped a commit runs again (MasterIndex::read_one_generation),
    // starting from the caller's stats.
    const SearchStats caller_stats = stats != nullptr ? *stats : SearchStats{};
    return index_.read_one_generation([&] {
        if (stats != nullptr) *stats = caller_stats;
        return search_one_generation(pattern, options, stats);
    });
}

std::vector<SearchResult> SearchEngine::search_one_generation(
    const std::string& pattern, const SearchOptions& options,
    SearchStats* stats) const {

    if (pattern.empty() || pattern.size() > kMaxSearchPatternBytes) {
        // Fail fast with a distinguishable signal. An empty result vector on
        // its own is indistinguishable from "valid query, no matches", so the
        // rejection reason rides out on SearchStats.
        if (stats != nullptr) {
            stats->error = pattern.empty()
                ? "search pattern cannot be empty"
                : "search pattern too long (max " +
                      std::to_string(kMaxSearchPatternBytes) + " bytes)";
        }
        return {};
    }

    // Fail fast on an uncompilable regex. Without this the pattern is handed
    // to find_content_matches, which fails to compile it once per candidate
    // file and returns no matches -- the caller then cannot distinguish a
    // broken query from an absent one (Karpathy rule 6). Compiling here also
    // means the per-file cache only ever sees patterns known to be good.
    if (options.use_regex) {
        RE2::Options ro(RE2::Quiet);
        ro.set_log_errors(false);
        ro.set_case_sensitive(!options.case_insensitive);
        RE2 probe(pattern, ro);
        if (!probe.ok()) {
            if (stats != nullptr) {
                stats->error = "invalid regex: " + probe.error();
            }
            return {};
        }
    }

    // An unrecognized symbol type is a caller mistake, not an empty corpus.
    // Left unvalidated it filtered every row away and returned zero matches --
    // the same answer a correct query gives, so the caller could not tell the
    // two apart and the handler's hint blamed its pattern (Karpathy rule 6).
    for (const auto& t : options.symbol_types) {
        if (canonical_symbol_type(t).empty()) {
            if (stats != nullptr) {
                stats->error = "unknown symbol_type '" + t + "' (valid: " +
                               canonical_symbol_type_list() + ")";
            }
            return {};
        }
    }

    // Karpathy rule 2: build path-filter regexes once per call, not per file.
    const FileScope scope(options, index_.config().project.root);
    if (!scope.error().empty()) {
        // A filter that cannot compile must not degrade into "no filter" —
        // that silently searches a superset of what the caller asked for.
        if (stats != nullptr) stats->error = scope.error();
        return {};
    }
    const std::string& proj_root = index_.config().project.root;

    // Trigram candidate set is meaningful only for literal patterns. For
    // regex queries we must scan all indexed files because the literal
    // shortlist cannot represent character classes / anchors.
    std::vector<FileID> candidates;
    if (options.use_regex || options.invert_match) {
        // Invert reports the lines that do NOT match, so a file containing no
        // match at all contributes every one of its lines -- exactly the files
        // the trigram shortlist is designed to exclude. Scoping invert to the
        // candidate set would drop them silently (rg -v does not).
        candidates = index_.get_all_file_ids();
    } else {
        // find_candidate_files returns the certified scan set: every file
        // except those an index with coverage proves pattern-free. An empty
        // set with `informative` true means "certified nowhere" — returning
        // no results is correct, not a reason to scan everything.
        candidates = index_.find_candidate_files(pattern,
                                                  options.case_insensitive);
    }
    if (candidates.empty()) return {};

    // Deterministic scan order (Karpathy rule 4). Both sources above are
    // built by walking an absl hash map (TrigramIndex's per-file counts,
    // MasterIndex::file_map), whose iteration order is randomized per
    // process. Selection below no longer depends on scan order (every match
    // is scored and BoundedTopK keeps the top rows under a total order), but
    // the sort keeps the scan itself reproducible between runs on an
    // identical corpus.
    std::sort(candidates.begin(), candidates.end());

    // Output cap = how many rows the caller gets AND the rank-preserving
    // retention bound. The old separate collection cap (max*8, hard 2000)
    // ranked only a FileID-order prefix, so the true best matches in
    // later-scanned files never entered scoring and dirs/total described that
    // prefix (MCP-2). Instead every candidate is scanned and scored, but only
    // the top-`retain` rows are kept: no single file can contribute more than
    // `retain` rows to a `retain`-row answer, so the global top-`retain` over
    // the per-file top-`retain` sets is exact. Counts and the dir histogram
    // are accumulated over EVERY match, which is what makes total_found and
    // dirs describe the full universe rather than a prefix.
    int output_cap = options.max_results;
    if (output_cap <= 0) {
        output_cap = (static_cast<int>(candidates.size()) >= 400) ? 25 : 0;
    }
    const int retain = output_cap;
    BoundedTopK topk(retain > 0 ? static_cast<size_t>(retain) : 0);

    // Pin the file snapshot once for the whole query: path resolution below
    // (filter + per-file path) reads a string_view into it, no per-call atomic
    // load or string copy.
    auto file_snap = index_.load_snapshot();

    // Definition sites for the queried identifier, resolved once per query
    // (one hash lookup, never per match) so a row that IS the symbol's
    // definition outranks the rows that merely reference it. Only for a
    // bare literal identifier: a regex, a phrase, or a substring of a
    // compound name has no single symbol it defines. This is what makes
    // `search SearchEngine` return the defining header at the top instead of
    // the lexicographically-first file that happens to mention it (MCP-2).
    DefinitionSites definition_sites;
    if (!options.use_regex && !options.invert_match &&
        pattern.find_first_of(" \t\r\n") == std::string_view::npos) {
        auto sym_snap = index_.ref_tracker().pin();
        // Case-fold only when the query is case-insensitive, so the exact-case
        // lookup stays a single hash probe in the common path.
        auto symbols = sym_snap->find_symbols_by_name(pattern);
        if (symbols.empty() && options.case_insensitive) {
            std::string lower(pattern);
            for (char& c : lower) {
                c = static_cast<char>(
                    std::tolower(static_cast<unsigned char>(c)));
            }
            if (lower != pattern) {
                auto lower_syms = sym_snap->find_symbols_by_name(lower);
                for (const auto& h : lower_syms) {
                    if (h && h->symbol.name == lower) symbols.push_back(h);
                }
            }
        }
        if (!symbols.empty()) {
            definition_sites.reserve(symbols.size());
            for (const auto& h : symbols) {
                if (h && is_navigable_definition(h->symbol.type) &&
                    !h->symbol.is_prototype()) {
                    definition_sites.emplace(
                        static_cast<uint64_t>(h->symbol.file_id),
                        h->symbol.line);
                }
            }
        }
    }

    // Symbol-type filter runs inside process_file, per line, before a row is
    // counted or competes for a retained slot: filtering after collection let
    // excluded rows consume the per-file cap and inflate total_found.
    std::shared_ptr<const ReferenceTracker::Snapshot> type_filter_snap;
    if (!options.symbol_types.empty()) {
        type_filter_snap = index_.ref_tracker().pin();
    }

    int total_matches = 0;
    DirHistogram dir_hist;

    std::vector<CandidateRow> file_rows;
    for (FileID fid : candidates) {
        std::string_view path = index_.id_to_path(*file_snap, fid);
        if (!scope.has(path)) continue;
        file_rows.clear();
        int file_matches =
            process_file(fid, path, pattern, options, retain, file_rows,
                         *file_snap, type_filter_snap.get(), definition_sites);
        if (file_matches <= 0) continue;

        // Counts are over all matches, not the retained subset.
        total_matches += file_matches;
        dir_hist.add(relative_to_root(path, proj_root), file_matches);

        for (auto& r : file_rows) topk.offer(r);
    }

    // Materialize only the survivors. match_text is sliced from the winning
    // row's byte range, and context is extracted here, so the scan path builds
    // no SearchResult, path copy, or match string for a discarded row.
    std::vector<CandidateRow> survivors = topk.take_sorted();
    std::vector<SearchResult> results;
    results.reserve(survivors.size());
    std::string reloaded;
    std::optional<FileID> reloaded_file;
    for (auto& c : survivors) {
        SearchResult r;
        r.file_id = c.file_id;
        r.path = std::string(c.path);
        r.line = c.line;
        r.column = c.column;
        r.score = c.score;
        r.from_synonym = c.from_synonym;
        // Resolve bytes once per survivor when either the match text or the
        // context needs them. An LRU-evicted file still gets both: it was
        // reloaded into a request-local buffer on the scan path, so re-resolve
        // from disk here rather than handing the store an empty read (the
        // latter silently produced an empty context block).
        const bool need_content =
            c.match_end > c.match_start || options.max_context_lines > 0;
        std::string_view content;
        if (need_content) {
            auto stored = index_.file_content_store().get_content(c.file_id);
            if (stored.empty()) {
                // One read for a run of rows of the same file, not one a row.
                if (!reloaded_file || *reloaded_file != c.file_id) {
                    reloaded =
                        index_.reload_evicted_content(*file_snap, c.file_id);
                    reloaded_file = c.file_id;
                }
                content = reloaded;
            } else {
                content = stored;
            }
        }
        if (c.match_end > c.match_start &&
            static_cast<int>(content.size()) >= c.match_end) {
            r.match_text.assign(
                content.substr(static_cast<size_t>(c.match_start),
                               static_cast<size_t>(c.match_end - c.match_start)));
        }
        if (options.max_context_lines > 0) {
            r.context =
                c.match_end > c.match_start &&
                        static_cast<int>(content.size()) >= c.match_end
                    ? ContextExtractor::extract_lines_at(
                          content, static_cast<size_t>(c.match_start), c.line,
                          options.max_context_lines)
                    : context_extractor_.extract(c.file_id, {}, c.line,
                                                 options.max_context_lines,
                                                 content);
        }
        // Stamp the innermost enclosing symbol so `context.block_type` /
        // `context.block_name` are populated. This is the search row
        // builder for the served `/search`, MCP search and CLI `lci search`
        // paths (the block list above is intentionally empty: block-aware
        // line extraction is not wired). Without this every row carried the
        // "lines" sentinel and the CLI `--context-filter function|class`
        // post-filter (src/cli/rank_options.h) kept nothing (INC-4).
        // Resolved per survivor, never per candidate; empty on a top-level
        // hit, which the filter's TopLevel bucket accepts.
        if (auto enclosing =
                index_.enclosing_symbol_at(c.file_id, c.line, c.column)) {
            r.context.block_type = std::string(to_string(enclosing->type));
            r.context.block_name = enclosing->name;
        }
        results.push_back(std::move(r));
    }
    // Final total order includes match_text as the last tie-break (rank()'s
    // rule); candidate_before omitted it because equal rows are duplicates.
    SearchCoordinator::rank(results);

    // Record the TRUE universe — the handler reports this instead of the old
    // total==max cap-saturation lie. There is no collection cap any more, so
    // the count is exact and hit_collection_cap stays false.
    if (stats != nullptr) {
        stats->total_found = total_matches;
        stats->hit_collection_cap = false;
        dir_hist.fill(*stats);
    }

    // topk already holds at most `retain` rows in rank order.
    if (output_cap > 0 && static_cast<int>(results.size()) > output_cap) {
        results.resize(static_cast<size_t>(output_cap));
    }
    return results;
}

// Multi-pattern OR-merge with per-result coverage tracking. Mirrors Go's
// searchAndDeduplicate (handlers.go:1372). Karpathy rule 2: results map
// pre-reserved; we move rather than copy results into the accumulator.
std::vector<SearchResult> SearchEngine::search(
    const std::vector<std::string>& patterns,
    const SearchOptions& options, SearchStats* stats) const {
    static const std::vector<SearchPatternMetadata> kNoMetadata;
    return search(patterns, kNoMetadata, options, stats);
}

std::vector<SearchResult> SearchEngine::search(
    const std::vector<std::string>& patterns,
    const std::vector<SearchPatternMetadata>& metadata,
    const SearchOptions& options, SearchStats* stats) const {

    if (patterns.empty()) return {};
    if (patterns.size() == 1) {
        if (!metadata.empty() && metadata[0].case_insensitive) {
            SearchOptions po = options;
            po.case_insensitive = true;
            auto rs = search(patterns[0], po, stats);
            for (auto& r : rs) r.from_synonym = metadata[0].synonym;
            return rs;
        }
        return search(patterns[0], options, stats);
    }

    struct ResultKey {
        FileID file_id;
        int line;
        bool operator==(const ResultKey& o) const {
            return file_id == o.file_id && line == o.line;
        }
    };
    struct ResultKeyHash {
        size_t operator()(const ResultKey& k) const {
            // FNV-ish mix; deterministic across runs.
            size_t h = std::hash<uint64_t>()(static_cast<uint64_t>(k.file_id));
            h ^= std::hash<int>()(k.line) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };

    struct Slot {
        SearchResult result;
        std::vector<size_t> matched_by;  // indexes into `patterns`
    };

    auto append_match = [](std::vector<std::string>& matches,
                           const std::string& match) {
        if (std::find(matches.begin(), matches.end(), match) == matches.end()) {
            matches.push_back(match);
        }
    };

    absl::flat_hash_map<ResultKey, Slot, ResultKeyHash> acc;
    if (options.max_results > 0) {
        acc.reserve(static_cast<size_t>(options.max_results) * patterns.size());
    }

    // Per-pattern search uses the SAME options (use_regex / filter / etc.).
    SearchOptions per_opts = options;
    // Multi-pattern coverage takes over scoring; do not double-cap per call.
    per_opts.max_results = options.max_results > 0 ? options.max_results * 4
                                                    : 0;

    bool any_sub_hit_cap = false;
    for (size_t i = 0; i < patterns.size(); ++i) {
        bool duplicate_pattern = false;
        for (size_t j = 0; j < i; ++j) {
            const auto left = i < metadata.size() ? metadata[i]
                                                  : SearchPatternMetadata{};
            const auto right = j < metadata.size() ? metadata[j]
                                                    : SearchPatternMetadata{};
            if (patterns[i] == patterns[j] &&
                left.case_insensitive == right.case_insensitive &&
                left.synonym == right.synonym) {
                duplicate_pattern = true;
                break;
            }
        }
        if (duplicate_pattern) continue;

        // Semantic split terms and synonyms use concept matching, so an
        // expanded `dialog` matches the identifier component in ExportDialog.
        SearchOptions p_opts = per_opts;
        if (i < metadata.size() && metadata[i].case_insensitive) {
            p_opts.case_insensitive = true;
        }
        SearchStats sub_stats;
        auto rs = search(patterns[i], p_opts,
                         stats != nullptr ? &sub_stats : nullptr);
        if (stats != nullptr) {
            if (sub_stats.hit_collection_cap ||
                sub_stats.total_found > static_cast<int>(rs.size())) {
                any_sub_hit_cap = true;
            }
            if (stats->error.empty() && !sub_stats.error.empty()) {
                stats->error = sub_stats.error;
            }
        }
        const bool is_synonym = i < metadata.size() && metadata[i].synonym;
        for (auto& r : rs) {
            r.from_synonym = is_synonym;
            append_match(r.match_texts, r.match_text);
            ResultKey k{r.file_id, r.line};
            auto it = acc.find(k);
            if (it == acc.end()) {
                acc.emplace(std::move(k), Slot{std::move(r), {i}});
            } else {
                it->second.matched_by.push_back(i);
                const bool all_synonyms =
                    it->second.result.from_synonym && r.from_synonym;
                if (r.score > it->second.result.score) {
                    auto matches = std::move(it->second.result.match_texts);
                    for (const auto& match : r.match_texts) {
                        append_match(matches, match);
                    }
                    it->second.result = std::move(r);
                    it->second.result.match_texts = std::move(matches);
                } else {
                    for (const auto& match : r.match_texts) {
                        append_match(it->second.result.match_texts, match);
                    }
                }
                // A row reached by BOTH an original and an expanded pattern is
                // an original-pattern hit: the caller's own word found it.
                it->second.result.from_synonym = all_synonyms;
            }
        }
    }

    // Coverage boost: +15% per extra match, cap +50%. Final score clamp ≤ 1.0
    // is intentionally NOT applied here — engine scores are not normalized to
    // [0,1] in C++ (kBaseMatchScore = 100). The boost is multiplicative on the
    // already-scored value, matching Go's relative behavior.
    std::vector<std::string> identifier_terms;
    for (size_t i = 0; i < patterns.size() && i < metadata.size(); ++i) {
        if (metadata[i].case_insensitive && !metadata[i].synonym &&
            patterns[i].find_first_of(" \t\r\n") == std::string::npos) {
            identifier_terms.push_back(patterns[i]);
        }
    }

    std::vector<SearchResult> out;
    out.reserve(acc.size());
    auto file_snapshot = identifier_terms.empty() ? nullptr : index_.load_snapshot();
    absl::flat_hash_map<FileID, std::string> reloaded_content;
    for (auto& [_, slot] : acc) {
        if (slot.matched_by.size() > 1) {
            double extra = static_cast<double>(slot.matched_by.size() - 1) *
                           kAdditionalPatternCoverageBoost;
            if (extra > kPatternCoverageBoostCap) {
                extra = kPatternCoverageBoostCap;
            }
            slot.result.score *= (1.0 + extra);
        }
        if (!identifier_terms.empty()) {
            auto line = index_.file_content_store().get_line_view(
                slot.result.file_id, slot.result.line - 1);
            if (line.empty()) {
                auto [it, inserted] = reloaded_content.try_emplace(
                    slot.result.file_id);
                if (inserted) {
                    it->second = index_.reload_evicted_content(
                        *file_snapshot, slot.result.file_id);
                }
                line = line_at_1_based(it->second, slot.result.line);
            }
            if (identifier_contains_all_terms(line, identifier_terms)) {
                slot.result.score *= (1.0 + kIdentifierCoverageBoost);
            }
        }
        out.emplace_back(std::move(slot.result));
    }

    SearchCoordinator::rank(out);

    if (stats != nullptr) {
        stats->total_found = static_cast<int>(out.size());
        stats->hit_collection_cap = any_sub_hit_cap;
        fill_dir_counts(out, index_.config().project.root, *stats);
    }

    if (options.max_results > 0 &&
        static_cast<int>(out.size()) > options.max_results) {
        const auto max = static_cast<size_t>(options.max_results);
        if (metadata.empty()) {
            // The caller asked for each pattern by name. Expanded words are
            // one question instead, answered in rank order.
            std::vector<std::vector<size_t>> matched_by;
            matched_by.reserve(out.size());
            for (const auto& row : out) {
                matched_by.push_back(std::move(
                    acc.find(ResultKey{row.file_id, row.line})
                        ->second.matched_by));
            }
            share_places_between_patterns(out, matched_by, patterns.size(),
                                          max);
        } else {
            out.resize(max);
        }
    }
    return out;
}

}  // namespace lci
