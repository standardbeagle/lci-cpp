#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

#include <lci/core/callers_report.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/project_dictionary.h>
#include <lci/core/symbol_source.h>
#include <lci/indexing/master_index.h>

namespace lci {

/// What can be asked of an element, from its tags to its whole code. Each
/// comes on its own and in any combination.
enum class Level : uint8_t {
    Tags,       // Author's words for it, and computed ones
    Name,       // Name, kind and place
    Signature,  // With the types in it and where they are defined
    Summary,    // One sentence: its comment's first, or `@lci:desc`
    Body,       // The code with the comment above it
    Parent,     // The names around it, and what the nearest one is for
    Related,    // Callers, callees, types, implementations, tests
    Meta,       // Size, complexity, use, effects, last change
};
inline constexpr int kLevelCount = 8;
std::string_view to_string(Level level);

class LevelSet {
  public:
    constexpr LevelSet() = default;
    constexpr LevelSet(std::initializer_list<Level> levels) {
        for (const Level level : levels) add(level);
    }
    constexpr void add(Level level) {
        bits_ |= static_cast<uint8_t>(1U << static_cast<uint8_t>(level));
    }
    constexpr bool has(Level level) const {
        return (bits_ >> static_cast<uint8_t>(level) & 1U) != 0;
    }
    constexpr void add(LevelSet other) { bits_ |= other.bits_; }

  private:
    uint8_t bits_{};
};

/// What comes when nothing is asked for.
inline constexpr LevelSet kDefaultLevels{Level::Tags, Level::Name,
                                         Level::Signature};
/// The levels of a comma list. The words that `include` took before are other
/// names for them; "all" is every level but the body. Empty with the reason in
/// `error` for a word that names none.
std::optional<LevelSet> parse_levels(std::string_view list,
                                     std::string& error);
/// The levels a request asks for: its `levels`, or its older `include`, where
/// the name always came along.
std::optional<LevelSet> asked_levels(const std::string& levels,
                                     const std::string& include,
                                     std::string& error);

/// Writes what an answer says of one element (a symbol of the index), one
/// level at a time, so that every command, tool and endpoint says the same
/// thing in the same fields. Keep one for all elements of an answer: the
/// scans behind `calls` and `lines_with_name` are shared by name. `index` and
/// `snap` must outlive it.
class ElementLevels {
  public:
    /// A body gets at most `max_body_lines`.
    ElementLevels(const MasterIndex& index,
                  const ReferenceTracker::Snapshot& snap,
                  int max_body_lines = kShowMaxLines);

    /// The id of the element and the levels asked for, nothing else. `Row` is
    /// for one of many: it leaves out what costs a search of the index or a
    /// call of git for each. `Estimate` is for a level nobody asked for, of
    /// which only the size counts: it leaves out all that looks through the
    /// references of the project.
    enum class Detail { Estimate, Row, Full };
    void write(nlohmann::json& out, const EnhancedSymbol& sym,
               std::string_view path, LevelSet levels, Detail detail);
    /// `costs`: how many characters each level not asked for would add for all
    /// elements written so far. Of `meta` that is the part known at once.
    void write_costs(nlohmann::json& answer) const;

    /// `name`, `type` and `line`; `file` unless `path` is empty, for answers
    /// that name the file once above their rows.
    static void name(nlohmann::json& out, const EnhancedSymbol& sym,
                     std::string_view path);
    /// `declaration`: true where the body is elsewhere, else left out.
    static void declaration(nlohmann::json& out, const EnhancedSymbol& sym);
    static void id(nlohmann::json& out, const EnhancedSymbol& sym);

    /// The whole signature; nothing when the element has none.
    static void signature(nlohmann::json& out, const EnhancedSymbol& sym);
    /// Its first line only. Some extractors keep the whole body in it.
    static void declaration_line(nlohmann::json& out,
                                 const EnhancedSymbol& sym);
    static void doc(nlohmann::json& out, const EnhancedSymbol& sym);

    /// The row of a listing over HTTP: name, id and the figures that are not
    /// zero.
    static void row(nlohmann::json& out, const EnhancedSymbol& sym,
                    std::string_view path);
    /// `end_line` and `lines_of_code` of an element longer than a line.
    static void extent(nlohmann::json& out, const EnhancedSymbol& sym);
    static void parameter_count(nlohmann::json& out,
                                const EnhancedSymbol& sym);
    static void receiver(nlohmann::json& out, const EnhancedSymbol& sym);

    /// The names around the element, outermost first.
    static void scope_chain(nlohmann::json& out, const EnhancedSymbol& sym);

    void caller_names(nlohmann::json& out, const EnhancedSymbol& sym,
                      const char* field = "callers") const;
    void callee_names(nlohmann::json& out, const EnhancedSymbol& sym) const;
    /// `shared_name`: belongs beside every count or list of callers or uses.
    void shared_name(nlohmann::json& out, const EnhancedSymbol& sym);

    /// Base types, interfaces and their other direction. `empty_lists` keeps
    /// the lists that have no name in them.
    void type_hierarchy(nlohmann::json& out, const EnhancedSymbol& sym,
                        bool empty_lists) const;

    /// Calls that may reach a function although no resolved edge says so:
    /// without them a count of 0 reads as unused.
    UnattributedCalls unattributed_calls(nlohmann::json& out,
                                         const EnhancedSymbol& sym);
    /// How many lines of the index hold the name at all.
    void lines_with_name(nlohmann::json& out, const EnhancedSymbol& sym);

  private:
    void tags(nlohmann::json& out, const EnhancedSymbol& sym);
    void types_in_signature(nlohmann::json& out, const EnhancedSymbol& sym);
    void summary(nlohmann::json& out, const EnhancedSymbol& sym);
    void body(nlohmann::json& out, const EnhancedSymbol& sym, Detail detail);
    void parent(nlohmann::json& out, const EnhancedSymbol& sym);
    void related(nlohmann::json& out, const EnhancedSymbol& sym);
    void meta(nlohmann::json& out, const EnhancedSymbol& sym, Detail detail);
    void last_change(nlohmann::json& out, const EnhancedSymbol& sym);
    void write_level(nlohmann::json& out, const EnhancedSymbol& sym,
                     std::string_view path, Level level, Detail detail);
    ReferenceTracker::Snapshot::SymbolHandle parent_of(
        const EnhancedSymbol& sym) const;
    std::string path_of(const EnhancedSymbol& sym) const;
    const ProjectDictionary& dictionary();

    const MasterIndex& index_;
    int max_body_lines_;
    std::shared_ptr<const ProjectDictionary> dictionary_;
    std::array<size_t, kLevelCount> costs_{};
    int asked_git_{};
    const ReferenceTracker::Snapshot& snap_;
    UnattributedCallCounter unattributed_;
    SharedNameCounter shared_names_;
    NameLineCounter lines_with_name_;
};

/// Function, method or constructor.
bool is_callable(const EnhancedSymbol& sym);
/// Classes and their like: what a signature can name.
bool is_type(SymbolType type);

/// The levels asked for of every element behind the targets of show_source:
/// `symbols`, `costs`, `not_found`, and in `text` why a target named nothing.
nlohmann::json levels_of(const MasterIndex& index,
                         const std::vector<std::string>& targets,
                         LevelSet asked, int max_lines,
                         const std::string& at = {});

}  // namespace lci
