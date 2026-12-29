#include <lci/core/symbol_filter.h>

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <system_error>
#include <tuple>

#include <lci/core/text.h>
#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>

namespace lci {

namespace {

// A broad file name must not answer with the whole repository.
constexpr size_t kMaxAmbiguousPaths = 20;

bool equals_ci(std::string_view a, std::string_view b) {
    return a.size() == b.size() && text::ascii_contains_ci(a, b);
}

}  // namespace

bool kind_matches(SymbolType type, const std::vector<SymbolType>& kinds) {
    return kinds.empty() ||
           std::find(kinds.begin(), kinds.end(), type) != kinds.end();
}

std::vector<SymbolType> parse_symbol_kinds(std::string_view list,
                                           std::string& error) {
    struct Alias {
        std::string_view name;
        SymbolType type;
    };
    static constexpr Alias kAliases[] = {
        {"func", SymbolType::Function},   {"fn", SymbolType::Function},
        {"cls", SymbolType::Class},       {"iface", SymbolType::Interface},
        {"var", SymbolType::Variable},    {"const", SymbolType::Constant},
    };
    static constexpr SymbolType kTypeKinds[] = {
        SymbolType::Type,  SymbolType::Struct, SymbolType::Interface,
        SymbolType::Class, SymbolType::Enum,   SymbolType::Record,
        SymbolType::Trait};

    std::vector<SymbolType> kinds;
    bool all = false;
    auto add = [&](std::string_view word) {
        if (word == "all") return all = true;
        if (word == "type") {
            kinds.insert(kinds.end(), std::begin(kTypeKinds),
                         std::end(kTypeKinds));
            return true;
        }
        for (const Alias& a : kAliases) {
            if (word != a.name) continue;
            kinds.push_back(a.type);
            return true;
        }
        for (int i = 0; i < kSymbolTypeCount; ++i) {
            const auto type = static_cast<SymbolType>(i);
            if (word != to_string(type)) continue;
            kinds.push_back(type);
            return true;
        }
        return false;
    };

    while (!list.empty()) {
        const size_t comma = list.find(',');
        std::string word = text::ascii_lower(list.substr(0, comma));
        list = comma == std::string_view::npos ? std::string_view{}
                                               : list.substr(comma + 1);
        word.erase(0, word.find_first_not_of(" \t"));
        word.erase(word.find_last_not_of(" \t") + 1);
        if (word.empty() || add(word)) continue;
        error = "unknown symbol kind '" + word + "'. Known kinds: all";
        for (int i = 0; i < kSymbolTypeCount; ++i) {
            error += ", ";
            error += to_string(static_cast<SymbolType>(i));
        }
        return {};
    }
    if (all) return {};
    return kinds;
}

bool SymbolFilter::matches(const EnhancedSymbol& sym) const {
    const int params = static_cast<int>(sym.parameter_count);
    if (!kind_matches(sym.symbol.type, kinds)) return false;
    if (exported && *exported != sym.is_exported) return false;
    if (!name.empty() && !text::ascii_contains_ci(sym.symbol.name, name))
        return false;
    if (!receiver.empty() && !equals_ci(sym.receiver_type, receiver))
        return false;
    if (min_complexity && sym.complexity < *min_complexity) return false;
    if (max_complexity && sym.complexity > *max_complexity) return false;
    if (min_params && params < *min_params) return false;
    if (max_params && params > *max_params) return false;
    return true;
}

bool is_the_path(std::string_view path, std::string_view root,
                 std::string_view asked) {
    if (path == asked) return true;
    if (asked.starts_with("./")) asked.remove_prefix(2);
    return relative_to_root(path, root) == asked;
}

bool wildcard_match(std::string_view str, std::string_view pat) {
    size_t s = 0, p = 0, star = std::string_view::npos, s_after_star = 0;
    while (s < str.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == str[s])) {
            ++s;
            ++p;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            s_after_star = s;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            s = ++s_after_star;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

namespace {

// "server.go" and "mcp/server.go" end "internal/mcp/server.go".
bool path_ends_with(std::string_view path, std::string_view tail) {
    if (!path.ends_with(tail)) return false;
    if (path.size() == tail.size()) return true;
    const char before = path[path.size() - tail.size() - 1];
    return before == '/' || before == '\\';
}

}  // namespace

bool path_matches_glob(std::string_view path, std::string_view pattern) {
    if (pattern.empty()) return true;
    if (pattern.find_first_of("*?") != std::string_view::npos) {
        return wildcard_match(path, pattern);
    }
    return path_ends_with(path, pattern);
}

bool glob_match_segment(std::string_view pattern, std::string_view text) {
    size_t px = 0, tx = 0;
    size_t star_px = std::string_view::npos;
    size_t star_tx = 0;

    while (tx < text.size()) {
        if (px < pattern.size() && pattern[px] == '*') {
            // Single * — does not cross '/'.
            star_px = px + 1;
            star_tx = tx;
            ++px;
            continue;
        }
        if (px < pattern.size() && pattern[px] == '?') {
            if (text[tx] != '/') {
                ++px;
                ++tx;
                continue;
            }
        } else if (px < pattern.size() && pattern[px] == text[tx]) {
            ++px;
            ++tx;
            continue;
        }
        // Backtrack to last star (but only if neither side has crossed '/').
        if (star_px != std::string_view::npos && text[star_tx] != '/') {
            px = star_px;
            ++star_tx;
            tx = star_tx;
            continue;
        }
        return false;
    }
    while (px < pattern.size() && pattern[px] == '*') ++px;
    return px == pattern.size();
}

bool glob_match_path_or_basename(std::string_view pattern,
                                 std::string_view path) {
    if (glob_match_segment(pattern, path)) return true;
    auto slash = path.find_last_of('/');
    if (slash == std::string_view::npos) return false;
    return glob_match_segment(pattern, path.substr(slash + 1));
}

std::string why_not_indexed(const std::string& root, const std::string& asked) {
    namespace fs = std::filesystem;
    // Nothing is said about files outside the project, also not of those that
    // a link in it leads to.
    std::error_code ec;
    // `//host/share` would ask another computer on Windows.
    if (asked.starts_with("//")) return "file not found: " + asked;
    const fs::path base = fs::canonical(root, ec);
    const fs::path full = ec ? fs::path{} : fs::canonical(base / asked, ec);
    const fs::path inside = ec ? fs::path{} : full.lexically_relative(base);
    if (!inside.empty() && *inside.begin() != ".." &&
        fs::is_regular_file(full, ec)) {
        return "file not in the index: " + asked +
               " exists, but the index leaves it out (`lci list --left-out` "
               "says why); read the file itself";
    }
    return "file not found: " + asked;
}

std::string not_in_commit(std::string_view asked, const std::string& at) {
    return "no file " + std::string(asked) + " in " + at +
           ", or the index leaves it out";
}

std::optional<FileChoice> choose_file(std::vector<FileCandidate> candidates) {
    if (candidates.empty()) return std::nullopt;
    std::sort(candidates.begin(), candidates.end(),
              [](const FileCandidate& a, const FileCandidate& b) {
                  return std::tie(a.path, a.id) < std::tie(b.path, b.id);
              });
    FileChoice out;
    out.id = candidates.front().id;
    out.path = candidates.front().path;
    if (candidates.size() == 1) return out;
    out.ambiguous_total = candidates.size();
    const size_t shown = std::min(candidates.size(), kMaxAmbiguousPaths);
    out.ambiguous.reserve(shown);
    for (size_t i = 0; i < shown; ++i)
        out.ambiguous.push_back(std::move(candidates[i].path));
    return out;
}

std::optional<FileChoice> find_indexed_file(const MasterIndex& index,
                                            std::string_view asked,
                                            bool wildcards) {
    if (asked.empty()) return std::nullopt;
    const std::string& root = index.config().project.root;
    const auto files = index.load_snapshot();
    std::vector<FileCandidate> candidates;
    for (const auto& [path, id] : files->file_map) {
        if (is_the_path(path, root, asked)) {
            candidates.assign(1, {path, id});
            break;
        }
        if (wildcards ? path_matches_glob(path, asked) ||
                            path_matches_glob(relative_to_root(path, root), asked)
                      : path_ends_with(path, asked)) {
            candidates.push_back({path, id});
        }
    }
    return choose_file(std::move(candidates));
}

}  // namespace lci
