#include <lci/search/search_engine.h>
#include <lci/search/symbol_type_alias.h>

#include <lci/core/reference_tracker.h>
#include <lci/core/text.h>
#include <lci/indexing/master_index.h>
#include <lci/language_map.h>

#include <absl/container/flat_hash_set.h>

#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace lci {

namespace {

/// Returns true if `actual` symbol-type matches any user-requested type.
/// Both sides go through canonical_symbol_type, so the aliases the MCP tool
/// description advertises (func, var, cls, ...) compare equal to the
/// SymbolType names they stand for. Comparing the raw strings, as this used
/// to, made every advertised alias filter all rows away.
/// Empty allow-list = accept all. `wanted` is expected to have been validated
/// by SearchEngine::search, so an unknown entry here cannot match anything.
bool symbol_type_matches_filter(const std::vector<std::string>& wanted,
                                std::string_view actual) {
    if (wanted.empty()) return true;
    auto actual_canonical = canonical_symbol_type(actual);
    if (actual_canonical.empty()) return false;
    for (const auto& w : wanted) {
        if (canonical_symbol_type(w) == actual_canonical) return true;
    }
    return false;
}

}  // namespace

std::vector<SearchMatch> SearchEngine::find_matches(
    std::string_view content,
    std::string_view pattern,
    const SearchOptions& options) const {
    return find_content_matches(content, pattern, options);
}

double SearchEngine::score_result(const SearchResult& result,
                                   std::string_view pattern) const {
    // kNonSymbolPenalty is unconditional: see its declaration. Search never
    // resolves a match to a symbol here, so the `has_symbol` parameter this
    // used to take was always false and the branch was dead.
    double score = kBaseMatchScore + kNonSymbolPenalty;
    score += score_file_type(result.path, index_.is_test_file(result.file_id));
    score += static_cast<double>(calculate_pattern_complexity(pattern)) * 0.5;
    return score;
}

int SearchEngine::process_file(
    FileID file_id,
    std::string_view path,
    std::string_view pattern,
    const SearchOptions& options,
    int per_file_cap,
    std::vector<CandidateRow>& out,
    const FileSnapshot& snap,
    const ReferenceTracker::Snapshot* type_filter,
    const DefinitionSites& definition_sites) const {

    auto content_sv = index_.file_content_store().get_content(file_id);
    // LRU-evicted-but-searchable: the file is still a trigram/postings
    // candidate but its bytes were evicted. Silently skipping it is a false
    // negative — reload into a request-local buffer (read path stays
    // lock-free; the store is not mutated).
    std::string reloaded;
    if (content_sv.empty()) {
        reloaded = index_.reload_evicted_content(snap, file_id);
        if (reloaded.empty()) return 0;
        content_sv = reloaded;
    }

    const bool is_test = index_.attr_registry().is_test(snap.attr_of(file_id));
    if (options.exclude_tests && is_test) return 0;

    // Resolved once per file, not per match: '#' means a comment in some
    // languages and a preprocessor directive in others, and the comment filter
    // below needs to tell them apart. language_info_for_path is a constexpr
    // table lookup on the extension, so this is a few byte compares.
    const LangId file_lang = language_info_for_path(path).language;

    // Scan EVERY occurrence. per_file_cap bounds the rows this file RETAINS
    // (the top-quality pending set below); it must never bound the
    // occurrences considered. Truncating raw byte offsets to the cap ran
    // before line dedup, the comment filter and ranking, so two hits on one
    // line spent two slots, comment lines spent slots and yielded nothing,
    // the file's best row past the cap was never ranked, total_found counted
    // only the prefix, and invert reported matching lines past the cap.
    // options.max_count_per_file is grep -m: it caps matching LINES that
    // survive the filters, applied in the loops below (0 = unlimited).
    // Rows key on lines and read only each line's first match, so the scan
    // keeps one match per line: holding every occurrence cost a SearchMatch
    // per byte of a dense minified line.
    SearchOptions scan_options = options;
    scan_options.max_count_per_file = std::numeric_limits<int>::max();
    const int line_cap = options.max_count_per_file;
    auto matches = find_content_matches(content_sv, pattern, scan_options,
                                        MatchScope::FirstPerLine);
    // Invert reports non-matching lines, so a file with zero matches is the
    // most productive input there is -- it contributes all of its lines.
    if (matches.empty() && !options.invert_match) return 0;

    // Block-aware context is not yet wired; context_extractor falls back to
    // line-window extraction with an empty block list.
    std::vector<BlockBoundary> blocks;

    // Comment-exclusion needs block-comment state the per-line predicate lacks:
    // a continuation line (" * prose") is indistinguishable from a continued
    // expression ("* stats.confidence);") on its own. Scan the file once (only
    // when the flag is on) to get the byte spans of every /* */ block; both
    // filter loops then classify a line by containment with a monotonic cursor,
    // O(lines + spans) and no per-line allocation (Karpathy rule 2).
    std::vector<CommentByteRange> comment_spans;
    if (options.exclude_comments) {
        comment_spans = scan_block_comment_ranges(content_sv, file_lang);
    }

    // Deduplicate by line within this file.
    absl::flat_hash_set<int> seen_lines;

    // Monotonic cursor into comment_spans for the match loop (lines are
    // visited in ascending order via cursor_line_start).
    size_t comment_span_pos = 0;

    // Incremental line cursor. find_matches emits matches with strictly
    // ascending start offsets, so the line number and line start of the next
    // match are always at or after the previous one. Resolving each match
    // with search_line_number + search_line_start restarted the scan at byte
    // 0 twice per match -- O(file_size x matches) per file, which on a file
    // with many hits dominated the whole query. Walking forward once makes it
    // O(file_size) per file. Emitted line/column values are unchanged: both
    // helpers define line as 1 + newlines strictly before the offset and line
    // start as the byte after the last preceding newline, which is exactly
    // what the cursor accumulates.
    int cursor = 0;
    int cursor_line = 1;
    int cursor_line_start = 0;
    const int content_len = static_cast<int>(content_sv.size());

    // Returns the text of the line starting at `line_start`, newline trimmed.
    auto line_text_at = [&](int line_start) -> std::string_view {
        int end = line_start;
        while (end < content_len && content_sv[static_cast<size_t>(end)] != '\n') {
            ++end;
        }
        if (end > line_start &&
            content_sv[static_cast<size_t>(end - 1)] == '\r') {
            --end;
        }
        return content_sv.substr(static_cast<size_t>(line_start),
                                 static_cast<size_t>(end - line_start));
    };

    // The file-and-pattern score component is identical for every match in the
    // file, so it is computed once here and added to each candidate's quality.
    const double file_score = options.invert_match
                                  ? 0.0
                                  : kBaseMatchScore + kNonSymbolPenalty +
                                        score_file_type(path, is_test) +
                                        static_cast<double>(
                                            calculate_pattern_complexity(
                                                pattern)) *
                                            0.5;

    // Within one file the file-and-pattern component is constant, so the rows
    // worth retaining are simply the `per_file_cap` highest match-quality ones.
    // Rows below that can never win the global top-`per_file_cap`: their own
    // file already supplies `per_file_cap` rows that outrank them.
    // `per_file_cap <= 0` means unbounded output: retain every row.
    struct PendingRow {
        int line;
        int column;
        int match_start;
        int match_end;
        double quality;
    };
    std::vector<PendingRow> pending;
    if (per_file_cap > 0) pending.reserve(static_cast<size_t>(per_file_cap));

    // Line -> innermost symbol, built on the file's first matched line and
    // only under a symbol_types filter: one pass over the file's symbols
    // instead of one per matched line.
    std::vector<const EnhancedSymbol*> symbol_at_line;
    bool symbol_at_line_built = false;

    // Once full, the rows are a heap with the worst on top, so a better row
    // replaces it in O(log n): every occurrence in the file gets here, and the
    // cap may be as large as the server's ceiling.
    // Worst = lowest quality, and among equals the LATEST line: equal-score
    // rows rank earlier lines first (candidate_before), so that is the row a
    // capped answer gives up.
    auto better = [](const PendingRow& a, const PendingRow& b) {
        return a.quality != b.quality ? a.quality > b.quality
                                      : a.line < b.line;
    };
    auto keep_pending = [&](PendingRow row) {
        const auto cap = static_cast<size_t>(per_file_cap);
        if (per_file_cap <= 0 || pending.size() < cap) {
            pending.push_back(row);
            if (per_file_cap > 0 && pending.size() == cap)
                std::make_heap(pending.begin(), pending.end(), better);
            return;
        }
        if (row.quality > pending.front().quality) {
            std::pop_heap(pending.begin(), pending.end(), better);
            pending.back() = row;
            std::push_heap(pending.begin(), pending.end(), better);
        }
    };

    int match_count = 0;

    // symbol_types: a row survives only when its line's innermost symbol has
    // a wanted type. Both the invert branch and the match loop below consult
    // it before the cap and the count, so neither can return or count a row
    // the filter excludes.
    auto line_passes_type_filter = [&](int line) {
        if (type_filter == nullptr) return true;
        if (!symbol_at_line_built) {
            symbol_at_line = type_filter->innermost_symbol_by_line(file_id);
            symbol_at_line_built = true;
        }
        const EnhancedSymbol* sym =
            static_cast<size_t>(line) < symbol_at_line.size()
                ? symbol_at_line[static_cast<size_t>(line)]
                : nullptr;
        return sym != nullptr &&
               symbol_type_matches_filter(options.symbol_types,
                                          to_string(sym->symbol.type));
    };

    if (options.invert_match) {
        // Mark every line carrying a match, then emit the rest. One forward
        // pass each, no per-line allocation (Karpathy rule 2). Invert rows all
        // score 0, so rank() orders them by path then line; each file retains
        // its first `per_file_cap` non-matching lines, which preserves the
        // global top-K by the same per-file argument (a file cannot fill more
        // than K output slots).
        absl::flat_hash_set<int> matching_lines;
        matching_lines.reserve(matches.size());
        for (const auto& match : matches) {
            int ms = match.start < 0 ? 0 : match.start;
            if (ms > content_len) ms = content_len;
            for (; cursor < ms; ++cursor) {
                if (content_sv[static_cast<size_t>(cursor)] == '\n') {
                    ++cursor_line;
                }
            }
            matching_lines.insert(cursor_line);
        }

        int line_no = 1;
        int line_start = 0;
        size_t span_pos = 0;
        for (int i = 0; i <= content_len; ++i) {
            bool at_end = (i == content_len);
            if (!at_end && content_sv[static_cast<size_t>(i)] != '\n') continue;
            if (at_end && i == line_start) break;  // no trailing partial line

            if (!matching_lines.contains(line_no) &&
                line_passes_type_filter(line_no)) {
                if (!options.exclude_comments ||
                    !line_is_comment_only_with_spans(
                        content_sv, line_start, i, file_lang, comment_spans,
                        span_pos)) {
                    if (line_cap > 0 && match_count >= line_cap) break;
                    ++match_count;
                    if (per_file_cap <= 0 ||
                        static_cast<int>(out.size()) < per_file_cap) {
                        auto text = line_text_at(line_start);
                        out.push_back(CandidateRow{
                            file_id, path, line_no, 0,
                            line_start, static_cast<int>(line_start +
                                                         text.size()),
                            0.0, false});
                    }
                }
            }
            ++line_no;
            line_start = i + 1;
        }
        return match_count;
    }

    for (const auto& match : matches) {
        int match_start = match.start < 0 ? 0 : match.start;
        if (match_start > content_len) match_start = content_len;
        for (; cursor < match_start; ++cursor) {
            if (content_sv[static_cast<size_t>(cursor)] == '\n') {
                ++cursor_line;
                cursor_line_start = cursor + 1;
            }
        }
        int line = cursor_line;

        if (seen_lines.contains(line)) continue;
        seen_lines.insert(line);

        // A comment-only line is dropped; a code line with a TRAILING comment
        // is kept, matching the CLI's rule. Block-comment continuation lines
        // need the enclosing span, so classify with the per-file block spans.
        if (options.exclude_comments) {
            const int line_end =
                search_line_end(content_sv, cursor_line_start);
            if (line_is_comment_only_with_spans(
                    content_sv, cursor_line_start, line_end, file_lang,
                    comment_spans, comment_span_pos)) {
                continue;
            }
        }

        if (!line_passes_type_filter(line)) continue;

        if (line_cap > 0 && match_count >= line_cap) break;

        int col = match_start - cursor_line_start;

        // Match-quality bonus, computed here because this is the only point
        // where the match offsets and the file bytes are both available.
        // kBaseMatchScore is subtracted out: score_result contributes it once.
        // The line start is the incremental cursor we already maintain --
        // calculate_match_quality would call search_line_start, whose backward
        // scan is O(bytes to line start) and becomes quadratic on minified
        // single-line files.
        double quality = 0.0;
        if (is_word_boundary(content_sv, match.start) &&
            is_word_boundary(content_sv, match.end)) {
            quality += kWordBoundaryBonus;
        }
        int trimmed_start = cursor_line_start;
        while (trimmed_start < content_len &&
               (content_sv[static_cast<size_t>(trimmed_start)] == ' ' ||
                content_sv[static_cast<size_t>(trimmed_start)] == '\t')) {
            ++trimmed_start;
        }
        if (match_start == trimmed_start) quality += kLineStartBonus;
        if (!definition_sites.empty() &&
            definition_sites.contains({static_cast<uint64_t>(file_id), line})) {
            quality += kDefinitionBonus;
        }
        if (match.end > match.start && match.end <= content_len &&
            content_sv.substr(static_cast<size_t>(match.start),
                              static_cast<size_t>(match.end - match.start)) ==
                pattern) {
            quality += kExactCaseBonus;
        }

        ++match_count;
        keep_pending(PendingRow{line, col, match.start, match.end, quality});
    }

    // Offer the file's retained rows. Their order does not matter because the global collector re-orders survivors.
    out.reserve(out.size() + pending.size());
    for (auto& row : pending) {
        out.push_back(CandidateRow{
            file_id, path, row.line, row.column, row.match_start,
            row.match_end, row.quality + file_score, false});
    }
    return match_count;
}

}  // namespace lci
