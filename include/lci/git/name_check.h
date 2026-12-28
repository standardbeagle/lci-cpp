#pragma once

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include <lci/core/element_levels.h>
#include <lci/core/project_dictionary.h>
#include <lci/git/types.h>

namespace lci {

class MasterIndex;

namespace git {

/// Checks names against the words and the habits of the project. A finding
/// names the project's word and an element that has it.
class NameCheck {
  public:
    explicit NameCheck(const MasterIndex& index);

    /// The case that the language uses. A test may also have any case that a
    /// tenth of the project's own tests have.
    std::optional<NamingFinding> of_case(const SymbolInfo& named) const;

    /// Has the concept a name here already, does the name mix two names of one
    /// concept, is there an element whose name says the same in other words?
    std::vector<NamingFinding> of_words(const SymbolInfo& named);

    /// Does a search for what the element's comment says it is find it among
    /// the first three? Only for an element of the index with a comment.
    std::optional<NamingFinding> of_search(const SymbolInfo& named);

  private:
    /// Fetched when first needed: the case of a name needs none.
    const ProjectDictionary& dictionary();
    ReferenceTracker::Snapshot::SymbolHandle indexed(
        const SymbolInfo& named) const;
    SymbolInfo described(const EnhancedSymbol& sym) const;

    const MasterIndex& index_;
    std::shared_ptr<const ProjectDictionary> dictionary_;
    std::shared_ptr<const ReferenceTracker::Snapshot> symbols_;
    /// Per language, how many tests there are of each case style.
    std::map<Language, std::array<int, 5>> tests_by_case_;
};

/// `findings` for a name that is thought of or in use, and the `elements` that
/// a search for its words finds, with `costs`. `named.type` and
/// `named.file_path` may be empty.
nlohmann::json name_answer(const MasterIndex& index, const SymbolInfo& named,
                           LevelSet levels, int limit);

}  // namespace git
}  // namespace lci
