#pragma once

#include <string_view>

#include <nlohmann/json_fwd.hpp>

#include <lci/core/element_levels.h>
#include <lci/search/search_options.h>

namespace lci {

class MasterIndex;

/// How many elements a search in plain words names before its lines.
inline constexpr int kElementsShown = 10;

/// Whether a search is a question in plain words, such as `worktree folder`,
/// and not a name, a piece of code or a regular expression.
bool is_question(std::string_view pattern);

/// The elements that a question means, best first, by the project's own words:
/// `elements` with the levels asked for and the words of the question each
/// answers to in `matched`, and `costs`. Of `options` it keeps to the files,
/// the symbol types and `exclude_tests`; `error` says which of them is wrong.
nlohmann::json elements_for(const MasterIndex& index, std::string_view question,
                            const SearchOptions& options, LevelSet levels,
                            int limit);

/// What the project calls something: in `words`, for each word asked, the term
/// of its glossary, how many elements have it in their name, the words that
/// names use where comments say it, and a guess only where the project says
/// nothing; then the same as elements_for.
nlohmann::json dictionary_answer(const MasterIndex& index,
                                 std::string_view question,
                                 const SearchOptions& options, LevelSet levels,
                                 int limit);

}  // namespace lci
