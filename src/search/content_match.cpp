#include <lci/search/search_engine.h>
#include <lci/semantic/name_splitter.h>

#include <absl/container/flat_hash_set.h>
#include <re2/re2.h>

#include <algorithm>
#include <cctype>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lci {

// -- Rich-search helpers ------------------------------------------------------
//
// All hot-path-safe: no allocation in inner loops, RE2 not std::regex, no
// per-call mutex. Karpathy rule 6 (fail fast): regex compile failure surfaces
// to the caller via empty-results, not silent fallback to literal — caller
// guards by validating SearchOptions.use_regex upstream.

namespace {

/// Returns true if pattern contains regex-suggestive syntax (Go
/// looksLikeRegex parity, handlers.go:86). Used by the MCP handler to opt
/// into a regex-fallback pass at reduced score. Pure (no allocation).
bool looks_like_regex_impl(std::string_view p) {
    if (p.empty()) return false;
    if (p.find('|') != std::string_view::npos) return true;
    if (p.find('[') != std::string_view::npos &&
        p.find(']') != std::string_view::npos) return true;
    if (p.front() == '^' || p.back() == '$') return true;
    for (size_t i = 0; i + 1 < p.size(); ++i) {
        char ch = p[i];
        char next = p[i + 1];
        if (ch == '\\') {
            switch (next) {
                case 'd': case 'w': case 's': case 'b':
                case 'D': case 'W': case 'S': case 'B':
                case '.': case '*': case '+': case '?':
                case '(': case ')': case '[': case ']':
                case '{': case '}': case '^': case '$':
                case '|': case '\\':
                    return true;
            }
        }
        if (ch == '.' && (next == '+' || next == '*' || next == '?')) {
            return true;
        }
        if (ch == '(' && next == '?') return true;
    }
    int depth = 0;
    for (char c : p) {
        if (c == '(') ++depth;
        else if (c == ')') --depth;
        else if (c == '|' && depth > 0) return true;
    }
    if (p.find('{') != std::string_view::npos &&
        p.find('}') != std::string_view::npos) {
        for (size_t i = 0; i + 2 < p.size(); ++i) {
            if (p[i] != '{') continue;
            size_t j = i + 1;
            while (j < p.size() && p[j] >= '0' && p[j] <= '9') ++j;
            if (j > i + 1 && j < p.size() && (p[j] == ',' || p[j] == '}')) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace

bool looks_like_regex(std::string_view pattern) {
    return looks_like_regex_impl(pattern);
}

void split_on_spaces(std::string_view input, std::vector<std::string>& out) {
    size_t i = 0;
    while (i < input.size()) {
        while (i < input.size() && std::isspace(static_cast<unsigned char>(input[i]))) ++i;
        size_t start = i;
        while (i < input.size() && !std::isspace(static_cast<unsigned char>(input[i]))) ++i;
        if (i > start) out.emplace_back(input.substr(start, i - start));
    }
}

std::vector<std::string> expand_pattern_semantic(std::string_view pattern) {
    // Mirror Go performSemanticExpansion's word-split component
    // (handlers.go:1271). Original pattern first (preserves score priority),
    // then >2-char unique words.
    std::vector<std::string> out;
    out.reserve(8);
    out.emplace_back(pattern);
    std::vector<std::string> words;
    split_on_spaces(pattern, words);
    if (words.size() <= 1) return out;
    absl::flat_hash_set<std::string> seen;
    seen.insert(out.front());
    for (auto& w : words) {
        if (w.size() <= 2) continue;
        if (seen.insert(w).second) {
            out.emplace_back(std::move(w));
        }
    }
    return out;
}

namespace {

std::string to_lower_copy(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

}  // namespace

const SynonymTable& default_synonym_table() {
    static const SynonymTable table = SynonymTable::build_default();
    return table;
}

std::vector<std::string> expand_pattern_semantic(std::string_view pattern,
                                                 const SynonymTable& table,
                                                 std::vector<SearchPatternMetadata>& metadata) {
    std::vector<std::string> out;
    metadata.clear();
    out.reserve(kMaxSynonymExpansion);

    // 1. Base set: original pattern first, then >2-char split words for
    //    multi-word queries (mirrors the no-synonym overload). Not synonyms.
    out.emplace_back(pattern);
    metadata.push_back({false, false});

    std::vector<std::string> words;
    split_on_spaces(pattern, words);

    absl::flat_hash_set<std::string> seen;
    seen.insert(out.front());

    // Words whose synonyms we look up: the bare word for a single-word query,
    // else each retained >2-char split word.
    std::vector<std::string> retained;
    if (words.size() <= 1) {
        if (!words.empty()) retained.push_back(std::move(words.front()));
    } else {
        for (auto& w : words) {
            if (w.size() <= 2) continue;
            if (seen.insert(w).second) {
                out.push_back(w);
                metadata.push_back({true, false});
                retained.push_back(std::move(w));
            }
        }
    }

    if (table.empty()) return out;

    // 2. Append synonyms of each retained word, deduped, bounded by the cap.
    //    Synonyms are lowercase word-concepts; flagged so the engine matches
    //    them case-insensitively.
    for (const auto& w : retained) {
        if (out.size() >= kMaxSynonymExpansion) break;
        std::string lw = to_lower_copy(w);
        for (const auto& syn : table.synonyms_of(lw)) {
            if (out.size() >= kMaxSynonymExpansion) break;
            if (seen.insert(syn).second) {
                out.push_back(syn);
                metadata.push_back({true, true});
            }
        }
    }
    return out;
}

bool identifier_contains_all_terms(
    std::string_view line, const std::vector<std::string>& terms) {
    if (terms.size() < 2) return false;

    static const NameSplitter splitter;
    size_t start = 0;
    while (start < line.size()) {
        while (start < line.size()) {
            const auto c = static_cast<unsigned char>(line[start]);
            if (std::isalnum(c) || c == '_') break;
            ++start;
        }
        size_t end = start;
        while (end < line.size()) {
            const auto c = static_cast<unsigned char>(line[end]);
            if (!std::isalnum(c) && c != '_') break;
            ++end;
        }
        if (end > start) {
            auto words = splitter.split_to_set(line.substr(start, end - start));
            const bool covers = std::all_of(
                terms.begin(), terms.end(), [&](const std::string& term) {
                    return words.contains(to_lower_copy(term));
                });
            if (covers) return true;
        }
        start = end + (end < line.size() ? 1 : 0);
    }
    return false;
}

// Shared literal/regex content matcher. Single source of truth for both the
// SearchEngine::find_matches read path and MasterIndex::execute_search (which
// previously hand-rolled an O(content×pattern) duplicate). thread_local RE2
// cache + lowercase buffers keep it allocation-free across files in a scan.
std::vector<SearchMatch> find_content_matches(
    std::string_view content,
    std::string_view pattern,
    const SearchOptions& options,
    MatchScope scope) {

    std::vector<SearchMatch> matches;
    if (pattern.empty() || content.empty()) return matches;
    // kMaxMatchesPerFile applies ONLY when the caller set no explicit
    // per-file budget. The scan stops at the cap: collecting past it and
    // trimming afterwards materialized every occurrence of a dense file.
    const size_t cap = static_cast<size_t>(options.max_count_per_file > 0
                                               ? options.max_count_per_file
                                               : kMaxMatchesPerFile);
    const bool first_per_line = scope == MatchScope::FirstPerLine;

    // Regex path uses RE2 (Karpathy rule: no std::regex). RE2 is compiled per
    // call here — for hot multi-file scans a future iteration can lift the
    // compile up to the SearchEngine::search caller. For now we follow Go's
    // shape: one match pass per file, compile once per pass via thread_local
    // cache keyed on (pattern, ci) to skip redundant compiles when the same
    // pattern is reused across files in the candidate loop.
    if (options.use_regex) {
        thread_local std::string cached_key;
        thread_local std::unique_ptr<RE2> cached_re;
        std::string key;
        key.reserve(pattern.size() + 3);
        key.append(pattern);
        key.push_back('|');
        key.push_back(options.case_insensitive ? 'i' : 's');
        if (key != cached_key || !cached_re || !cached_re->ok()) {
            RE2::Options ro(RE2::Quiet);
            ro.set_log_errors(false);
            ro.set_case_sensitive(!options.case_insensitive);
            // `(?m)` makes `^` and `$` mean a line in a whole-file pass, as
            // they do in `lci search -E`.
            std::string multiline = "(?m)";
            multiline.append(pattern);
            cached_re = std::make_unique<RE2>(multiline, ro);
            cached_key = std::move(key);
        }
        if (!cached_re->ok()) {
            // Fail fast on bad regex — caller sees empty results plus an
            // error surfaced upstream by validation. No silent fallback.
            return matches;
        }
        // Collects the matches inside `text`, a span of `content`; offsets
        // stay relative to `content`. Returns false once the cap is reached.
        const auto collect = [&](std::string_view text) {
            re2::StringPiece input(text.data(), text.size());
            re2::StringPiece m;
            size_t cursor = 0;
            while (cursor <= text.size() &&
                   cached_re->Match(input, cursor, text.size(),
                                    RE2::UNANCHORED, &m, 1)) {
                int start = static_cast<int>(m.data() - content.data());
                int end = start + static_cast<int>(m.size());
                const size_t local = static_cast<size_t>(m.data() - text.data());
                if (end <= start) {
                    // Zero-width match — advance one byte to avoid infinite loop.
                    cursor = local + 1;
                    continue;
                }
                if (options.word_boundary) {
                    if (!is_whole_word(content, start, end)) {
                        cursor = local + 1;
                        continue;
                    }
                }
                bool exact = is_word_boundary(content, start) &&
                             is_word_boundary(content, end);
                matches.push_back({start, end, exact});
                if (matches.size() >= cap) return false;
                cursor = local + m.size();
                if (first_per_line) {
                    // Resume on the next line; a match spanning lines still
                    // resumes after its own end.
                    const size_t nl = text.find('\n', local);
                    if (nl == std::string_view::npos) break;
                    cursor = std::max(cursor, nl + 1);
                }
            }
            return true;
        };
        if (content.find('\r') == std::string_view::npos) {
            collect(content);
        } else {
            // RE2 knows only \n as a line end, so in a whole-file pass `$`
            // stops short of a CRLF line's \r. Such files are matched a line
            // at a time with the ending stripped, the rule `lci search -E`
            // applies (grep_filters::without_line_ending).
            size_t line_start = 0;
            while (line_start < content.size()) {
                size_t nl = content.find('\n', line_start);
                size_t line_end = nl == std::string_view::npos ? content.size() : nl;
                size_t text_end = line_end;
                if (text_end > line_start && content[text_end - 1] == '\r') --text_end;
                if (!collect(content.substr(line_start, text_end - line_start))) {
                    break;
                }
                if (nl == std::string_view::npos) break;
                line_start = nl + 1;
            }
        }
        return matches;
    }

    // Per-query lowercase buffers are thread_local so case-insensitive
    // searches don't alloc per call (Karpathy rule 2 — no allocation in
    // inner loops). resize() shrinks when the next call's content is
    // smaller without freeing capacity.
    thread_local std::string lower_content;
    thread_local std::string lower_pattern;
    std::string_view search_content = content;
    std::string_view search_pattern = pattern;

    if (options.case_insensitive) {
        lower_content.resize(content.size());
        for (size_t i = 0; i < content.size(); ++i) {
            lower_content[i] = static_cast<char>(
                std::tolower(static_cast<unsigned char>(content[i])));
        }
        lower_pattern.resize(pattern.size());
        for (size_t i = 0; i < pattern.size(); ++i) {
            lower_pattern[i] = static_cast<char>(
                std::tolower(static_cast<unsigned char>(pattern[i])));
        }
        search_content = lower_content;
        search_pattern = lower_pattern;
    }

    size_t offset = 0;
    while (offset < search_content.size()) {
        auto found = search_content.find(search_pattern, offset);
        if (found == std::string_view::npos) break;

        int start = static_cast<int>(found);
        int end = start + static_cast<int>(pattern.size());

        if (options.word_boundary) {
            if (!is_whole_word(content, start, end)) {
                offset = found + 1;
                continue;
            }
        }

        bool exact = is_word_boundary(content, start) &&
                     is_word_boundary(content, end);

        matches.push_back({start, end, exact});
        if (matches.size() >= cap) break;
        if (first_per_line) {
            const size_t nl = search_content.find('\n', found);
            if (nl == std::string_view::npos) break;
            offset = nl + 1;
        } else {
            offset = found + 1;
        }
    }

    return matches;
}

}  // namespace lci
