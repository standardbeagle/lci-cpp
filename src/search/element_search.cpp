#include <lci/search/element_search.h>

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <nlohmann/json.hpp>

#include <lci/core/project_dictionary.h>
#include <lci/indexing/master_index.h>
#include <lci/search/file_scope.h>
#include <lci/search/search_engine.h>
#include <lci/search/symbol_type_alias.h>

namespace lci {

namespace {

/// An element with less of the best one's score than this answers to a word
/// or two by chance.
constexpr double kWeakest = 0.25;

/// Calls `take` with each part of `text` between spaces.
template <typename Take>
void for_each_part(std::string_view text, Take&& take) {
    constexpr std::string_view kSpace = " \t\r\n";
    size_t start = text.find_first_not_of(kSpace);
    while (start != std::string_view::npos) {
        const size_t end = text.find_first_of(kSpace, start);
        take(text.substr(start, end - start));
        start = text.find_first_not_of(kSpace, end);
    }
}

nlohmann::json other_words(
    const std::vector<ProjectDictionary::OtherWord>& words) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& w : words) {
        out.push_back({{"word", w.word}, {"elements", w.elements}});
    }
    return out;
}

nlohmann::json use_of(const ProjectDictionary& dictionary,
                      const std::string& word) {
    nlohmann::json out{{"word", word},
                       {"elements_named", dictionary.named_with(word)}};
    const Term* term = dictionary.term_for(word);
    if (term != nullptr) {
        out["term"] = {{"name", term->name},
                       {"meaning", term->meaning},
                       {"avoid", term->avoid},
                       {"file", term->file}};
        if (!term->in_code.empty()) out["term"]["in_code"] = term->in_code;
    }
    const auto names = dictionary.names_for(word, 5);
    if (!names.empty()) out["names_where_comments_say_it"] = other_words(names);
    if (term == nullptr && names.empty() && out["elements_named"] == 0) {
        out["guesses"] = other_words(dictionary.usual_synonyms(word));
    }
    return out;
}

nlohmann::json found_in(const MasterIndex& index,
                        const ProjectDictionary& dictionary,
                        std::string_view question,
                        const SearchOptions& options, LevelSet asked,
                        int limit) {
    const std::string& root = index.config().project.root;
    const FileScope scope(options, root);
    if (!scope.error().empty()) return {{"error", scope.error()}};
    std::vector<std::string_view> types;
    for (const auto& type : options.symbol_types) {
        types.push_back(canonical_symbol_type(type));
        if (types.back().empty()) {
            return {{"error", "unknown symbol_type '" + type + "' (valid: " +
                                  canonical_symbol_type_list() + ")"}};
        }
    }
    absl::flat_hash_map<FileID, bool> file_wanted;
    const auto wanted = [&](const EnhancedSymbol& sym) {
        if (!types.empty() &&
            std::find(types.begin(), types.end(),
                      canonical_symbol_type(to_string(sym.symbol.type))) ==
                types.end()) {
            return false;
        }
        const auto [it, is_new] = file_wanted.emplace(sym.symbol.file_id, false);
        if (is_new) {
            const std::string path = index.get_file_path(sym.symbol.file_id);
            it->second = scope.has(path) &&
                         !(options.exclude_tests &&
                           index.is_test_file(sym.symbol.file_id));
        }
        return it->second;
    };
    const auto found = dictionary.find(
        question, static_cast<size_t>(std::max(limit, 0)), wanted);

    const auto snap = index.ref_tracker().pin();
    ElementLevels levels(index, *snap);
    nlohmann::json rows = nlohmann::json::array();
    for (const FoundElement& f : found) {
        if (f.score < kWeakest * found.front().score) break;
        nlohmann::json row;
        levels.write(row, *f.symbol,
                     relative_to_root(
                         index.get_file_path(f.symbol->symbol.file_id), root),
                     asked, ElementLevels::Detail::Row);
        row["matched"] = f.matched;
        rows.push_back(std::move(row));
    }
    nlohmann::json out{{"elements", std::move(rows)}};
    levels.write_costs(out);
    return out;
}

}  // namespace

bool is_question(std::string_view pattern) {
    int words = 0;
    bool plain = true;
    for_each_part(pattern, [&](std::string_view part) {
        // The marks that end a word of a sentence.
        while (!part.empty() && (part.back() == ',' || part.back() == '.' ||
                                 part.back() == '?')) {
            part.remove_suffix(1);
        }
        plain = plain && !part.empty() &&
                std::all_of(part.begin(), part.end(), [](unsigned char c) {
                    return std::isalnum(c) != 0 || c >= 0x80 || c == '_' ||
                           c == '-' || c == '\'';
                });
        ++words;
    });
    return plain && words > 1;
}

nlohmann::json elements_for(const MasterIndex& index, std::string_view question,
                            const SearchOptions& options, LevelSet levels,
                            int limit) {
    return index.read_one_generation([&] {
        return found_in(index, *index.dictionary(), question, options, levels,
                        limit);
    });
}

nlohmann::json dictionary_answer(const MasterIndex& index,
                                 std::string_view question,
                                 const SearchOptions& options, LevelSet levels,
                                 int limit) {
    return index.read_one_generation([&] {
        const auto dictionary = index.dictionary();
        nlohmann::json out =
            found_in(index, *dictionary, question, options, levels, limit);
        if (out.contains("error")) return out;
        std::vector<std::string> asked;
        for_each_word(question, [&](std::string_view word) {
            if (std::find(asked.begin(), asked.end(), word) == asked.end()) {
                asked.emplace_back(word);
            }
        });
        // A term of several words is one word of the project.
        if (asked.size() > 1 && dictionary->term_for(question) != nullptr) {
            asked = {std::string(question)};
        }
        nlohmann::json words = nlohmann::json::array();
        for (const auto& word : asked) words.push_back(use_of(*dictionary, word));
        out["words"] = std::move(words);
        return out;
    });
}

}  // namespace lci
