#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include <absl/container/flat_hash_map.h>
#include <nlohmann/json.hpp>

#include <lci/core/reference_tracker.h>
#include <lci/language_map.h>

namespace lci {

/// Builds the shared callers-of JSON report consumed by the /callers HTTP
/// endpoint (CLI `lci callers`) and the MCP `callers` tool. One builder so
/// the two surfaces cannot drift.
///
/// Shape:
///   {
///     "symbol": "<name>",
///     "definitions": [{"name","type","file_path","line"}...],
///     "callers": [{"caller","caller_type","file_path","line",
///                  "call_lines":[...], "call_count":N}...],
///     "total_callers": N, "total_call_sites": N, "truncated": bool,
///     "summary": "<one line that counts every kind of site>",
///     "dynamic_call_sites":    [{"caller","file_path","line"}...],
///     "dynamic_certainty": "probable" | "possible",
///     "unresolved_call_sites": [{"caller","file_path","line"}...],
///     "other_language_call_sites": N
///     "shared_name": {"declarations": N, "note": "..."}   (see add_shared_name)
///     "lines_with_name": N, "lines_with_name_more": true   (added by callers)
///   }
/// `callers` groups confirmed sites by enclosing symbol, sorted by
/// (file_path, line) — deterministic across machines. Dynamic/unresolved
/// sites are listed separately and NEVER counted among confirmed callers
/// (consistent with the dynamic-dispatch marking in code_insight).
/// `total_callers` and `total_call_sites` count the confirmed ones only, so 0
/// there does not mean unused: `summary` says what else was found. A dynamic
/// site is "probable" when the index holds one implementation of the name and
/// "possible" when several share it.
/// Sites that only share the name with a definition in another language
/// family are counted in `other_language_call_sites` and not listed.
/// `max_callers` caps the confirmed caller groups (clamped to >= 1; every
/// surface already clamps into [1,1000], so there is no unlimited mode);
/// dynamic/unresolved lists are capped at the same bound.
/// `path_of` maps a FileID to the path to emit (typically root-relative).
nlohmann::json build_callers_report(
    const ReferenceTracker::Snapshot& snap, std::string_view name,
    int max_callers, const std::function<std::string(FileID)>& path_of);

/// `A::run` and `A.run` name `run`.
std::string_view last_name(std::string_view name);

/// Says in the report how many lines hold the name at all. A use that is no
/// call (a function given as a value, a call in markup) is among them only.
void add_lines_with_name(nlohmann::json& report, int count, bool more);

/// Says in `shared_name` that the uses in the answer are matched by name, where
/// the name has several declarations: overloads, a method and a property.
/// Nothing for one declaration, whose uses can mean no other.
void add_shared_name(nlohmann::json& out, int declarations);

/// How many declarations of one language family share a name, whatever their
/// kind and type. Not counted apart: a prototype whose body is in the index, a
/// constructor or a C typedef of a counted type, locals, modules and
/// namespaces. Keep one for all rows of an answer. `snap` must outlive it.
class SharedNameCounter {
  public:
    SharedNameCounter(const ReferenceTracker::Snapshot& snap,
                      std::function<std::string(FileID)> path_of)
        : snap_(snap), path_of_(std::move(path_of)) {}

    /// Of `A::run` it counts the declarations of `run`.
    int count(std::string_view name, LangFamily family);
    /// 1 for a symbol that is not counted itself: a local shares no uses.
    int count(const EnhancedSymbol& symbol);

  private:
    const ReferenceTracker::Snapshot& snap_;
    std::function<std::string(FileID)> path_of_;
    absl::flat_hash_map<std::pair<std::string, LangFamily>, int> by_name_;
};

/// Call sites that may call a symbol although no resolved edge says so.
struct UnattributedCalls {
    int dynamic{};
    int unresolved{};
    /// Every dynamic site can only mean this one implementation.
    bool probable{};
};

/// The calls that may reach a symbol beside its incoming references: sites of
/// its name, in its language family, that the graph has no edge to it for.
/// One scan of all references per name and family; keep one counter for all
/// rows of an answer. `snap` must outlive it.
class UnattributedCallCounter {
  public:
    UnattributedCallCounter(const ReferenceTracker::Snapshot& snap,
                            std::function<std::string(FileID)> path_of)
        : snap_(snap), path_of_(std::move(path_of)) {}

    UnattributedCalls count(const EnhancedSymbol& symbol);

  private:
    struct ByName {
        UnattributedCalls calls;
        // Dynamic sites by the bodiless declaration they resolve to.
        absl::flat_hash_map<SymbolID, int> to_declaration;
    };
    const ReferenceTracker::Snapshot& snap_;
    std::function<std::string(FileID)> path_of_;
    absl::flat_hash_map<std::pair<std::string, LangFamily>, ByName> by_name_;
};

}  // namespace lci
