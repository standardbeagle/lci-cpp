#include <algorithm>
#include <iterator>
#include <utility>

#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>

namespace lci {

namespace {

std::vector<SearchResult> search_one(const SearchEngine* engine,
                                     const MasterIndex& index,
                                     const std::string& pattern,
                                     const SearchOptions& options,
                                     SearchStats& stats) {
    if (engine) return engine->search(pattern, options, &stats);
    return index.search_with_options(pattern, options);
}

std::vector<SearchResult> search_any_of(
    const SearchEngine* engine, const MasterIndex& index,
    const std::vector<std::string>& patterns,
    const std::vector<SearchPatternMetadata>& metadata,
    const SearchOptions& options, SearchStats& stats) {
    if (engine) return engine->search(patterns, metadata, options, &stats);
    // Fallback for older indexers: OR-merge manually, honoring each
    // semantic pattern's case-insensitive matching metadata.
    std::vector<SearchResult> all;
    for (size_t i = 0; i < patterns.size(); ++i) {
        SearchOptions one = options;
        if (i < metadata.size() && metadata[i].case_insensitive) {
            one.case_insensitive = true;
        }
        auto found = index.search_with_options(patterns[i], one);
        all.insert(all.end(), std::make_move_iterator(found.begin()),
                   std::make_move_iterator(found.end()));
    }
    return all;
}

}  // namespace

std::vector<SearchResult> search_words(const SearchEngine* engine,
                                       const MasterIndex& index,
                                       const std::string& pattern,
                                       const SearchOptions& options,
                                       SearchStats& stats) {
    std::vector<SearchResult> results;
    if (!options.pattern_list.empty()) {
        results = search_any_of(engine, index, options.pattern_list, {},
                                options, stats);
    } else if (options.semantic && !options.use_regex &&
               !options.invert_match) {
        // Only plain words are expanded: a regular expression split at its
        // spaces is a different expression, and the lines without a synonym
        // include those with the pattern itself.
        std::vector<SearchPatternMetadata> metadata;
        const auto expanded = expand_pattern_semantic(
            pattern, engine ? engine->synonyms() : default_synonym_table(),
            metadata);
        results = expanded.size() > 1
                      ? search_any_of(engine, index, expanded, metadata,
                                      options, stats)
                      : search_one(engine, index, pattern, options, stats);
    } else {
        results = search_one(engine, index, pattern, options, stats);
    }

    // A pattern that looks like a regular expression and finds little as text
    // is searched again as one, for less score.
    if (options.use_regex ||
        results.size() >= static_cast<size_t>(options.max_results) ||
        !looks_like_regex(pattern)) {
        return results;
    }
    SearchStats literal_stats = stats;
    SearchOptions as_regex = options;
    as_regex.use_regex = true;
    auto regex_results = search_one(engine, index, pattern, as_regex, stats);
    for (auto& r : regex_results) r.score *= 0.7;
    // A line the literal pass already matched keeps its full-score copy.
    results = SearchCoordinator::merge(std::move(results),
                                       std::move(regex_results));
    SearchCoordinator::rank(results);
    // The regex pass overwrote the stats: keep the larger honest floor, and
    // the literal pass's directories when the regex pass found nothing.
    stats.hit_collection_cap |= literal_stats.hit_collection_cap;
    stats.total_found =
        std::max({literal_stats.total_found, stats.total_found,
                  static_cast<int>(results.size())});
    if (stats.dir_counts.empty()) {
        stats.dir_counts = std::move(literal_stats.dir_counts);
    }
    if (results.size() > static_cast<size_t>(options.max_results)) {
        results.resize(static_cast<size_t>(options.max_results));
    }
    return results;
}

}  // namespace lci
