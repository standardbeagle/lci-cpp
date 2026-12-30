#include <lci/core/project_dictionary.h>
#include <lci/indexing/master_index.h>

#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <lci/core/callers_report.h>

namespace lci {

namespace {

// -- Path-scope filtering (CLI trailing-path args) ----------------------------
//
// Mirrors the non-glob semantics of SearchEngine's file-local `path_in_scope`
// (src/search/engine.cpp) without lifting that anonymous-namespace helper out
// of an out-of-file scope: a scope entry matches a root-relative path when the
// path equals it (exact file) or is nested under it (directory prefix). Kept
// deliberately duplicated here — the CLI `lci grep/search <path>...` positional
// only ever passes real files or directory prefixes, never globs, so the glob
// branch is unneeded.

/// Normalizes a raw scope token: strips every leading "./" (also ".//") and any
/// trailing '/'.
std::string_view normalize_scope(std::string_view scope) {
    while (scope.starts_with("./")) {
        scope.remove_prefix(
            std::min(scope.find_first_not_of('/', 1), scope.size()));
    }
    while (scope.size() > 1 && scope.back() == '/') {
        scope.remove_suffix(1);
    }
    return scope;
}

/// True when `rel` (root-relative path) equals `scope` (exact file) or is
/// nested directly under it (directory prefix).
bool rel_in_scope(std::string_view rel, std::string_view scope) {
    if (scope.empty()) return false;
    if (rel.size() == scope.size()) return rel == scope;
    return rel.size() > scope.size() &&
           rel.substr(0, scope.size()) == scope && rel[scope.size()] == '/';
}

/// True when `rel` matches ANY of the normalized scope entries.
bool rel_in_any_scope(std::string_view rel,
                      const std::vector<std::string>& scopes) {
    for (const auto& s : scopes) {
        if (rel_in_scope(rel, normalize_scope(s))) return true;
    }
    return false;
}

/// Returns the portion of `abs` relative to `root` (root-relative path), or
/// `abs` unchanged when it does not sit under `root`.
///
/// Intentional duplicate of lci::relative_to_root (src/search/engine.cpp) —
/// reusing it would invert the indexing→search layering. Semantics must stay
/// identical except for the trailing-slash tolerance below, which the engine
/// copy does not need (its roots are pre-normalized).
std::string_view relative_to_root(std::string_view abs, std::string_view root) {
    while (root.size() > 1 && root.back() == '/') root.remove_suffix(1);
    if (root.empty() || abs.size() <= root.size()) return abs;
    if (abs.substr(0, root.size()) == root && abs[root.size()] == '/') {
        return abs.substr(root.size() + 1);
    }
    return abs;
}

}  // namespace

// -- Public search methods ----------------------------------------------------

std::vector<SearchResult> MasterIndex::search(const std::string& pattern,
                                               int max_context_lines) const {
    SearchOptions options;
    options.max_context_lines = max_context_lines;
    return search_with_options(pattern, options);
}

std::vector<SearchResult> MasterIndex::search_with_options(
    const std::string& pattern,
    const SearchOptions& options) const {
    SearchOptions opts = options;

    auto err = validate_search_input(pattern, opts);
    if (!err.empty()) return {};

    err = validate_search_components();
    if (!err.empty()) return {};

    // Pin once: the candidate list and every id->path lookup in the scan
    // read the same generation, and the sorted id vector is used in place
    // instead of copied. The trigram narrowing and the content check read
    // their own stores, so the whole scan runs in read_one_generation.
    auto results = read_one_generation([&]() -> std::vector<SearchResult> {
        auto file_snap = load_snapshot();
        if (file_snap->searchable_ids.empty()) return {};
        return execute_search(pattern, file_snap, opts);
    });
    search_count_.fetch_add(1, std::memory_order_relaxed);
    return results;
}

std::vector<FileID> MasterIndex::find_candidate_files(
    const std::string& pattern, bool case_insensitive,
    bool* informative) const {
    auto trigram_narrowing = trigram_index_.narrow(pattern, case_insensitive);
    auto postings_narrowing = postings_index_.narrow(pattern);
    if (informative != nullptr) {
        *informative =
            trigram_narrowing.informative() || postings_narrowing.informative;
    }

    auto all = searchable_file_ids();
    std::vector<FileID> scan_set;
    scan_set.reserve(all.size());
    for (FileID fid : all) {
        if (trigram_narrowing.certifies_absent(fid)) continue;
        if (postings_narrowing.informative &&
            !postings_narrowing.possible.contains(fid)) {
            continue;
        }
        scan_set.push_back(fid);
    }
    return scan_set;
}

std::shared_ptr<const ProjectDictionary> MasterIndex::dictionary() const {
    const auto current = [this]() -> std::shared_ptr<const ProjectDictionary> {
        const auto held = dictionary_.load(std::memory_order_acquire);
        return held && held->generation == generation_commit_count()
                   ? held->words
                   : nullptr;
    };
    if (auto words = current()) return words;
    std::lock_guard lock(dictionary_mu_);
    if (auto words = current()) return words;
    auto made = std::make_shared<HeldDictionary>();
    // Under the generation before the read: a commit since makes it old.
    made->words = read_one_generation([&] {
        made->generation = generation_commit_count();
        return std::make_shared<const ProjectDictionary>(*this);
    });
    dictionary_.store(made, std::memory_order_release);
    return made->words;
}

std::vector<SearchResult> MasterIndex::search_definitions(
    const std::string& pattern) const {
    SearchOptions options;
    options.declaration_only = true;
    options.max_context_lines = 5;
    // Every one: who shows fewer has to say how many there are.
    options.max_results = std::numeric_limits<int>::max();
    return search_with_options(pattern, options);
}

MasterIndex::NameLines MasterIndex::count_lines_with_name(
    const std::string& name) const {
    constexpr int kMostLines = 2000;
    NameLines out;
    if (name.empty()) return out;
    SearchOptions options;
    options.word_boundary = true;
    out.count = read_one_generation([&] {
        const auto file_snap = load_snapshot();
        const auto trigrams = trigram_index_.narrow(name, false);
        const auto postings = postings_index_.narrow(name);
        int count = 0;
        for (FileID fid : file_snap->searchable_ids) {
            if (count > kMostLines) break;
            if (trigrams.certifies_absent(fid)) continue;
            if (postings.informative && !postings.possible.contains(fid)) {
                continue;
            }
            const auto held = file_content_store_->get_file(fid);
            const std::string reloaded =
                held ? std::string() : reload_evicted_content(*file_snap, fid);
            options.max_count_per_file = kMostLines + 1 - count;
            count += static_cast<int>(
                find_content_matches(held ? held->view() : reloaded, name,
                                     options, MatchScope::FirstPerLine)
                    .size());
        }
        return count;
    });
    out.more = out.count > kMostLines;
    out.count = std::min(out.count, kMostLines);
    return out;
}

const MasterIndex::NameLines& NameLineCounter::of(std::string_view symbol_name) {
    const auto [it, first] = counted_.try_emplace(std::string(last_name(symbol_name)));
    if (first) it->second = index_.count_lines_with_name(it->first);
    return it->second;
}

std::vector<SearchResult> MasterIndex::search_references(
    const std::string& symbol) const {
    SearchOptions options;
    options.usage_only = true;
    options.max_context_lines = 5;
    return search_with_options(symbol, options);
}

std::string MasterIndex::get_file_path(FileID file_id) const {
    return id_to_path(file_id);
}

std::vector<std::string> MasterIndex::scopes_without_indexed_match(
    const std::vector<std::string>& scopes) const {
    std::vector<std::string> unmatched;
    if (scopes.empty()) return unmatched;

    // Membership is checked against the FULL indexed file set (not the
    // pattern-narrowed trigram candidates) so this answers "is this path
    // indexed at all?" independent of whether the current pattern happens to
    // occur inside it. A scope that matches an indexed file but whose pattern
    // has zero hits is a legitimate empty result, NOT an unindexed-path error.
    auto file_snap = load_snapshot();
    std::string_view root = config().project.root;
    for (const auto& scope : scopes) {
        std::string_view norm = normalize_scope(scope);
        bool found = false;
        for (const auto& [abs_path, fid] : file_snap->file_map) {
            (void)fid;
            std::string_view rel = relative_to_root(abs_path, root);
            if (rel_in_scope(rel, norm)) {
                found = true;
                break;
            }
        }
        if (!found) unmatched.push_back(scope);
    }
    return unmatched;
}

std::vector<FileID> MasterIndex::get_all_file_ids() const {
    auto snap = load_snapshot();
    std::vector<FileID> ids;
    ids.reserve(snap->file_map.size());
    for (const auto& [path, fid] : snap->file_map) {
        ids.push_back(fid);
    }
    return ids;
}

// The files search may return: those whose attribute activates Search. Every
// shipped attribute does, so a default corpus is searched exactly as before;
// a project that switches it off for a tree (a vendored bundle, generated
// protobufs) gets those files out of every result while they stay in the
// index, where refs and file listing still need them.
//
// The set is precomputed at snapshot publish. Deriving it here cost ~10ms per
// search on the fastapi corpus — a file_attrs probe per file, paid twice
// because search() and find_candidate_files() each derived it.
std::vector<FileID> MasterIndex::searchable_file_ids() const {
    return load_snapshot()->searchable_ids;
}

// -- Validation helpers -------------------------------------------------------

std::string MasterIndex::validate_search_input(
    const std::string& pattern, SearchOptions& options) const {
    if (pattern.empty()) {
        return "search pattern cannot be empty";
    }
    if (pattern.size() > 1000) {
        return "search pattern too long";
    }
    if (options.max_results < 0) {
        return "max results cannot be negative";
    }
    if (options.max_results == 0) {
        options.max_results = 100;
    }
    return {};
}

std::string MasterIndex::validate_search_components() const {
    // Trigram index is always available (owned by value).
    // Reference tracker is always available (owned by value).
    return {};
}

// -- Search execution ---------------------------------------------------------

// Caller probe (task 01M3J09SEHGB9RQW7PC0EKTF1M, criterion 1).
//
// Callers of MasterIndex::search_with_options / execute_search and their
// disposition for "one ranking door: every search surface calls
// SearchEngine::search":
//
//   search_with_options
//   - src/server/handlers_search.cpp:86  (/search)      REROUTED to
//       SearchEngine::search when an engine is published; fallback to
//       search_with_options only for an engine-less index (mirrors MCP).
//   - src/server/handlers_search.cpp:266 (/references)  KEPT: usage/context
//       listing, not ranked search; it wants FileID-stable ordering and the
//       structured context, and never emitted a ranking claim.
//   - src/mcp/handlers_search.cpp:593,607              KEPT: existing
//       no-engine fallback (MCP-2 already routes through SearchEngine::search
//       when an engine exists; this is the older-indexer shim).
//   - src/indexing/master_index_search.cpp:75,126,134  KEPT: internal
//       convenience wrappers (search/search_definitions/search_references).
//   - tests/* and benchmarks                           KEPT: test/bench seams.
//   execute_search
//   - src/indexing/master_index_search.cpp:92          KEPT: the literal
//       engine used by search_with_options, which itself survives only for
//       the callers above.

std::vector<SearchResult> MasterIndex::execute_search(
    const std::string& pattern,
    const std::shared_ptr<const FileSnapshot>& file_snap,
    const SearchOptions& options) const {

    // execute_search is fully lock-free. Each index it reads serves a stable,
    // pinned snapshot for the dereference window:
    //   - Reference: pin() holds the ReferenceTracker RCU snapshot, so the raw
    //     const EnhancedSymbol* returned by find_symbols_by_name (sorted and
    //     dereferenced below) stay valid even as a concurrent reindex publishes
    //     a new snapshot (01KSWHQ742 phases 2-3).
    //   - Content: every content access pins the FileContent shared_ptr via
    //     get_file (01KSWHQ742 phase 1).
    //   - Trigram/Postings: internal RCU, return file IDs BY VALUE
    //     (prereq 01KSRKRW8VZB3AEJ97GGNJDMJW).
    // No lock is taken here (the IndexLockManager has since been retired).
    auto refs_snap = ref_tracker_.pin();

    // The caller pinned the file snapshot for the whole query, so id_to_path
    // resolves to a string_view into reverse_file_map with no per-result
    // atomic load or string copy (path is copied into SearchResult::path
    // exactly once).

    // A body before what only declares it, and symbols of that very name before
    // members like `Store::Open`: the limit on results must not cut off what
    // was asked for.
    const auto by_place = [&pattern](const auto& lhs, const auto& rhs) {
        const auto key = [&pattern](const auto& sym) {
            return std::tuple(sym->symbol.declaration_only,
                              sym->symbol.name != pattern, sym->symbol.file_id,
                              sym->symbol.line, sym->symbol.column, sym->id);
        };
        return key(lhs) < key(rhs);
    };

    if (options.declaration_only) {
        auto symbols = refs_snap->find_symbols_by_name(pattern);
        std::sort(symbols.begin(), symbols.end(), by_place);

        std::vector<SearchResult> results;
        results.reserve(symbols.size());
        for (const auto& sym : symbols) {
            if (static_cast<int>(results.size()) >= options.max_results) break;

            SearchContext ctx =
                extract_context(sym->symbol.file_id, sym->symbol.line,
                                options.max_context_lines);
            int column = sym->symbol.column;
            if (!ctx.lines.empty()) {
                const int line_idx = sym->symbol.line - ctx.start_line;
                if (line_idx >= 0 &&
                    line_idx < static_cast<int>(ctx.lines.size())) {
                    const std::string& line_text =
                        ctx.lines[static_cast<size_t>(line_idx)];
                    const size_t pos = line_text.find(sym->symbol.name);
                    if (pos != std::string::npos) {
                        column = static_cast<int>(pos);
                    }
                }
            }

            SearchResult r;
            r.file_id = sym->symbol.file_id;
            r.path = std::string(id_to_path(*file_snap, sym->symbol.file_id));
            r.line = sym->symbol.line;
            r.column = column;
            r.match_text = sym->symbol.name;
            r.symbol_id = sym->id;
            r.context = std::move(ctx);
            // Declaration hits are themselves definitions; the row's block
            // is the symbol's own kind. Stamp the real type so
            // `--context-filter function|class` can match it, falling back
            // to the enclosing container then the "lines" sentinel.
            if (auto enclosing = enclosing_symbol_at(
                    sym->symbol.file_id, sym->symbol.line,
                    sym->symbol.column)) {
                r.context.block_type = std::string(to_string(enclosing->type));
                r.context.block_name = enclosing->name;
            } else {
                r.context.block_type = "lines";
                r.context.block_name = sym->symbol.name;
            }
            results.push_back(std::move(r));
        }
        return results;
    }

    if (options.usage_only) {
        auto symbols = refs_snap->find_symbols_by_name(pattern);
        std::sort(symbols.begin(), symbols.end(), by_place);

        std::vector<SearchResult> results;
        for (const auto& sym : symbols) {
            auto refs = refs_snap->get_symbol_references(sym->id, "incoming");
            std::sort(refs.begin(), refs.end(),
                      [](const auto& lhs, const auto& rhs) {
                          if (lhs.file_id != rhs.file_id) {
                              return lhs.file_id < rhs.file_id;
                          }
                          if (lhs.line != rhs.line) {
                              return lhs.line < rhs.line;
                          }
                          return lhs.column < rhs.column;
                      });

            for (const auto& ref : refs) {
                if (static_cast<int>(results.size()) >= options.max_results) {
                    return results;
                }

                SearchResult r;
                r.file_id = ref.file_id;
                r.path = std::string(id_to_path(*file_snap, ref.file_id));
                r.line = ref.line;
                r.column = ref.column;
                r.match_text = pattern;
                r.context =
                    extract_context(ref.file_id, ref.line,
                                    options.max_context_lines);
                if (auto enclosing =
                        enclosing_symbol_at(ref.file_id, ref.line,
                                            ref.column)) {
                    r.context.block_type =
                        std::string(to_string(enclosing->type));
                    r.context.block_name = enclosing->name;
                }
                results.push_back(std::move(r));
            }
        }
        return results;
    }

    // Candidate selection is CERTIFIED-ABSENCE narrowing: a file is skipped
    // only when an index that actually covers it proves the pattern cannot
    // occur there. Anything else — postings-PARTIAL residue, trigram data
    // covering a different subset of the corpus, a pattern the tokenizer
    // cannot represent (phrase with a space, substring of an identifier,
    // mixed-case token searched case-sensitively) — falls through to the
    // verify scan. The former layering treated any non-empty index result
    // as a narrowing, so residue candidate sets suppressed the scan-all
    // fallback and those pattern classes returned empty with no error.
    //
    // Every filter here is evaluated LAZILY, per file, in ascending FileID
    // order, and the walk stops once max_results rows are collected. Skipping
    // a filter never changes the output (a file is skipped only when it
    // provably holds no match, and the exact scan decides everything else),
    // so the work a filter costs is the only thing at stake:
    //   - the trigram bloom probe and the path-scope test are cheap per file;
    //     running them over every searchable file up front cost ~95 ns per
    //     file even when the first file filled the result cap
    //     (BM_SearchMediumIndex: 200 files, answered by file 0);
    //   - the postings narrowing is a one-time build (hash sets over every
    //     matching posting list, plus a full vocabulary pass for an edge run)
    //     that only pays for itself by pruning bloom false positives. It is
    //     built on the first FRUITLESS scan — the first moment it could have
    //     saved work — so a query answered by its first candidates never
    //     pays for it, and any other query pays at most one extra file scan.
    // searchable_ids is sorted at snapshot publish; scan order is FileID
    // order, deterministic across runs.
    auto trigram_narrowing =
        trigram_index_.narrow(pattern, options.case_insensitive);
    std::optional<PostingsIndex::Narrowing> postings_narrowing;
    std::string_view scope_root = config().project.root;

    std::vector<SearchResult> results;

    for (FileID fid : file_snap->searchable_ids) {
        if (static_cast<int>(results.size()) >= options.max_results) break;

        // Path-scope filter (CLI trailing-path args): root-relative match,
        // exact file or directory prefix, OR across all path_scopes entries.
        // Applied before any scan so out-of-scope files never spend the
        // max_results cap.
        if (!options.path_scopes.empty() &&
            !rel_in_any_scope(
                relative_to_root(id_to_path(*file_snap, fid), scope_root),
                options.path_scopes)) {
            continue;
        }
        if (trigram_narrowing.certifies_absent(fid)) continue;
        if (postings_narrowing && postings_narrowing->informative &&
            !postings_narrowing->possible.contains(fid)) {
            // Postings cover every indexed file: a file with no postings
            // entry and no PARTIAL mark has no >=3-char token run at all,
            // so it cannot contain any of the pattern's usable runs.
            continue;
        }

        // General text search: scan file content for pattern matches.
        // Pin the FileContent shared_ptr for the whole scan: get_content /
        // get_line_offsets each return a view / pointer into a snapshot whose
        // local shared_ptr dies at the call's return, so a concurrent
        // invalidate_file swap could free the FileContent mid-scan. Holding the
        // shared_ptr keeps both the content view and line_offsets alive
        // lock-free — this is the lifetime role the Content ReadGuard played.
        auto fc = file_content_store_->get_file(fid);
        std::string_view content_sv;
        std::string reloaded;
        std::vector<uint32_t> reloaded_offsets;
        const std::vector<uint32_t>* line_offsets = nullptr;
        if (fc) {
            content_sv = fc->view();
            line_offsets = &fc->line_offsets;
        } else {
            // LRU-evicted-but-searchable candidate: skipping it would be a
            // silent false negative. Reload from disk into a request-local
            // buffer (store untouched, read path lock-free).
            reloaded = reload_evicted_content(*file_snap, fid);
            if (reloaded.empty()) continue;
            content_sv = reloaded;
            reloaded_offsets = compute_line_offsets(content_sv);
            line_offsets = &reloaded_offsets;
        }
        if (content_sv.empty()) continue;

        // Single disciplined matcher, shared with SearchEngine::find_matches.
        // Replaces the former bespoke O(content×pattern) tolower double-loop;
        // thread_local lowercase buffers keep the case-insensitive path
        // allocation-free across the candidate scan.
        //
        // Per-file collection is bounded by the REMAINING result budget, not
        // the hidden kMaxMatchesPerFile constant: that default silently
        // returned 100 of N matches for dense files (an error-table file
        // with 1200 hits yielded 101 results against -n 1000000) — the
        // silent-cap class this codebase keeps re-fixing.
        SearchOptions scan_options = options;
        if (scan_options.max_count_per_file <= 0) {
            scan_options.max_count_per_file =
                options.max_results - static_cast<int>(results.size());
        }
        auto matches = find_content_matches(content_sv, pattern, scan_options);
        if (matches.empty()) {
            if (!postings_narrowing) {
                postings_narrowing = postings_index_.narrow(pattern);
            }
            continue;
        }

        // Line numbers resolve via binary search over the precomputed
        // line-start offsets (line_offsets, set above: pinned fc's offsets
        // or the reloaded buffer's) instead of rescanning from offset 0 per
        // match (the former O(matches×filesize) quadratic).

        // Resolve the path once per file (was once per match — every match in a
        // file shares the same path).
        std::string_view path_view = id_to_path(*file_snap, fid);

        for (const auto& m : matches) {
            if (static_cast<int>(results.size()) >= options.max_results) break;

            int line;
            int col;
            if (line_offsets != nullptr && !line_offsets->empty()) {
                line = search_binary_line_offset(*line_offsets, m.start);
                col = m.start - static_cast<int>(
                          (*line_offsets)[static_cast<size_t>(line - 1)]);
            } else {
                line = search_line_number(content_sv, m.start);
                col = m.start - search_line_start(content_sv, m.start);
            }

            SearchResult r;
            r.file_id = fid;
            r.path = std::string(path_view);
            r.line = line;
            r.column = col;
            r.match_text = pattern;
            // Baseline score parity with Go's literal-match scorer:
            // a flat 855.5 for plain-substring hits keeps text-mode
            // result ordering deterministic and matches the Go output.
            r.score = 855.5;
            r.context = extract_context(fid, line, options.max_context_lines);
            // Stamp the enclosing block so the CLI `--context-filter`
            // post-filter (rank_options.h) has a block_type to match. Empty
            // (not the "lines" sentinel) on a top-level hit, which the
            // filter's TopLevel bucket accepts either way.
            if (auto enclosing = enclosing_symbol_at(fid, line, col)) {
                r.context.block_type = std::string(to_string(enclosing->type));
                r.context.block_name = enclosing->name;
            }
            results.push_back(std::move(r));
        }
    }

    return results;
}

std::optional<Symbol> MasterIndex::enclosing_symbol_at(FileID file_id, int line,
                                                       int column) const {
    if (file_id == FileID{0} || line <= 0) return std::nullopt;

    // Fast path: the RCU spatial index returns the most-specific
    // (smallest-span) covering symbol in O(log n + span), lock-free. It is
    // only trusted when the innermost symbol is a real CONTAINER; a
    // Variable (local/parameter) is not a block, and the spatial index
    // cannot skip past it to the enclosing container on its own.
    if (auto sym = symbol_location_index_.find_symbol_at_position(
            file_id, line, column)) {
        if (sym->type != SymbolType::Variable) return sym;
    }

    // Slow path (variant-of-local hit): ReferenceTracker::Snapshot::
    // get_symbol_at_line implements the innermost-non-variable rule (the
    // MCP-1 fix), so a hit inside a local or parameter still resolves to
    // its enclosing function/class. Linear in the file's symbol count, only
    // reached when a local shadows the container at this line.
    auto snap = ref_tracker_.pin();
    auto handle = snap->get_symbol_at_line(file_id, line);
    if (handle != nullptr && handle->symbol.type != SymbolType::Variable) {
        return handle->symbol;
    }
    return std::nullopt;
}

SearchContext MasterIndex::extract_context(FileID file_id, int match_line,
                                            int max_context_lines) const {
    SearchContext ctx;
    if (max_context_lines <= 0) return ctx;

    // Pin the FileContent for this function: the line views below alias into
    // it until they are copied into ctx.lines. A bare get_content view could be
    // freed by a concurrent invalidate_file before that copy.
    auto fc = file_content_store_->get_file(file_id);
    std::string_view content_sv;
    std::string reloaded;
    if (fc) {
        content_sv = fc->view();
    } else {
        // LRU-evicted content: reload so results from evicted-but-searchable
        // files still carry context (see the candidate scan above).
        reloaded = reload_evicted_content(*load_snapshot(), file_id);
        if (reloaded.empty()) return ctx;
        content_sv = reloaded;
    }
    if (content_sv.empty()) return ctx;

    // Slice the context window straight out of the precomputed line-start
    // offsets. This used to re-split the WHOLE file into a lines vector on
    // every call, which is once per search result — O(results x filesize) of
    // scanning and one vector allocation each, to read at most
    // 2*max_context_lines+1 lines.
    //
    // The offsets carry the same line decomposition the split produced:
    // offsets[0] is 0 and each subsequent entry is the byte after a '\n' that
    // is not the file's last byte, so offsets.size() equals the old
    // lines.size() and a trailing '\n' never opens a new line.
    static const std::vector<uint32_t> kNoOffsets;
    const std::vector<uint32_t>* offsets = fc ? &fc->line_offsets : &kNoOffsets;
    std::vector<uint32_t> computed;
    if (offsets->empty()) {
        // Content stored without offsets (non-store callers). Derive them
        // with the canonical routine rather than a second private splitter.
        computed = compute_line_offsets(content_sv);
        offsets = &computed;
    }

    int total_lines = static_cast<int>(offsets->size());
    if (total_lines == 0) return ctx;

    int line_idx = match_line - 1;  // Convert 1-based to 0-based.
    if (line_idx < 0) line_idx = 0;
    if (line_idx >= total_lines) line_idx = total_lines - 1;

    int ctx_start = std::max(0, line_idx - max_context_lines);
    int ctx_end = std::min(total_lines - 1, line_idx + max_context_lines);

    ctx.start_line = ctx_start + 1;  // Back to 1-based.
    ctx.end_line = ctx_end + 1;

    // Mirrors Go's reference behavior: each intermediate line is stored
    // without its trailing '\n' separator, but the last line of a file that
    // ends with '\n' keeps the trailing newline. This makes /search and
    // /references context arrays bit-identical to the Go output.
    ctx.lines.reserve(static_cast<size_t>(ctx_end - ctx_start + 1));
    for (int i = ctx_start; i <= ctx_end; ++i) {
        size_t begin = (*offsets)[static_cast<size_t>(i)];
        size_t end = (i + 1 < total_lines)
                         // Drop the '\n' that opened the next line.
                         ? (*offsets)[static_cast<size_t>(i + 1)] - 1
                         // Final line: runs to EOF, trailing '\n' included.
                         : content_sv.size();
        ctx.lines.emplace_back(content_sv.substr(begin, end - begin));
    }

    return ctx;
}

}  // namespace lci
