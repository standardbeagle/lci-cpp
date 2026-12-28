#pragma once

#include <string>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

#include <lci/core/callers_report.h>
#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>

namespace lci {

/// Writes what an answer says of one element (a symbol of the index), one
/// level at a time, so that every command, tool and endpoint says the same
/// thing in the same fields. Keep one for all elements of an answer: the
/// scans behind `calls` and `lines_with_name` are shared by name. `index` and
/// `snap` must outlive it.
class ElementLevels {
  public:
    ElementLevels(const MasterIndex& index,
                  const ReferenceTracker::Snapshot& snap);

    /// `name`, `type` and `line`; `file` unless `path` is empty, for answers
    /// that name the file once above their rows.
    static void name(nlohmann::json& out, const EnhancedSymbol& sym,
                     std::string_view path);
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
    const MasterIndex& index_;
    const ReferenceTracker::Snapshot& snap_;
    UnattributedCallCounter unattributed_;
    NameLineCounter lines_with_name_;
};

/// Function, method or constructor.
bool is_callable(const EnhancedSymbol& sym);

}  // namespace lci
