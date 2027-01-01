#include <lci/core/callers_report.h>

#include <algorithm>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <lci/core/element_levels.h>
#include <lci/language_map.h>

namespace lci {

std::string_view last_name(std::string_view name) {
    if (auto pos = name.rfind("::"); pos != std::string_view::npos)
        return name.substr(pos + 2);
    if (auto pos = name.rfind('.'); pos != std::string_view::npos)
        return name.substr(pos + 1);
    return name;
}

void add_lines_with_name(nlohmann::json& report, int count, bool more) {
    report["lines_with_name"] = count;
    if (more) report["lines_with_name_more"] = true;
}

void add_shared_name(nlohmann::json& out, int declarations) {
    if (declarations < 2) return;
    out["shared_name"] = {
        {"declarations", declarations},
        {"note",
         "uses are matched by name and may belong to another declaration"}};
}

namespace {

using Snapshot = ReferenceTracker::Snapshot;
using CallSite = Snapshot::CallSite;

/// One confirmed caller group: an enclosing symbol plus its call sites.
struct CallerGroup {
    SymbolID caller{};
    std::string caller_name;   // "<file scope>" when caller == 0
    std::string caller_type;   // "" for file scope
    std::string file_path;     // caller's file (site file for file scope)
    int line{};                // caller's declaration line (first site line
                               // for file scope)
    std::vector<int> call_lines;
};

/// Emits an unattributable site list (dynamic / unresolved), capped like
/// the confirmed groups. Caller name resolved when the site has an
/// enclosing symbol; the site's own location always emitted.
nlohmann::json build_site_list(const Snapshot& snap,
                               const std::vector<CallSite>& sites,
                               size_t cap,
                               const std::function<std::string(FileID)>& path_of) {
    nlohmann::json arr = nlohmann::json::array();
    const size_t n = std::min(sites.size(), cap);
    for (size_t i = 0; i < n; ++i) {
        const auto& s = sites[i];
        nlohmann::json j;
        if (s.caller != 0) {
            if (auto h = snap.get_enhanced_symbol(s.caller)) {
                j["caller"] = h->symbol.name;
            }
        }
        j["file_path"] = path_of(s.file_id);
        j["line"] = s.line;
        arr.push_back(std::move(j));
    }
    return arr;
}

/// Language family of a file. One path lookup per file.
class FamilyLookup {
  public:
    explicit FamilyLookup(const std::function<std::string(FileID)>& path_of)
        : path_of_(path_of) {}

    LangFamily operator()(FileID file) {
        auto [it, fresh] = families_.try_emplace(file, LangFamily::kUnknown);
        if (fresh) it->second = language_info_for_path(path_of_(file)).family;
        return it->second;
    }

  private:
    const std::function<std::string(FileID)>& path_of_;
    absl::flat_hash_map<FileID, LangFamily> families_;
};

bool same_family(LangFamily a, LangFamily b) {
    return a == b || a == LangFamily::kUnknown || b == LangFamily::kUnknown;
}

/// Drops the unattributed sites of files in a language family that no
/// definition belongs to and returns how many it dropped: a TypeScript
/// `x.Move()` does not call a C# `Move`. Unknown families stay.
int drop_other_languages(Snapshot::CallersResult& result,
                         FamilyLookup& family_of) {
    if (result.definitions.empty()) return 0;
    int dropped = 0;
    for (auto* sites : {&result.dynamic, &result.unresolved}) {
        dropped += static_cast<int>(std::erase_if(*sites, [&](const CallSite& s) {
            return std::none_of(
                result.definitions.begin(), result.definitions.end(),
                [&](const auto& d) {
                    return same_family(family_of(d->symbol.file_id),
                                       family_of(s.file_id));
                });
        }));
    }
    return dropped;
}

/// What `name` is called by at a site whose receiver type is unknown.
bool is_constructor(const Symbol& s) {
    if (s.type == SymbolType::Constructor) return true;
    // C++ out of line: Type::Type.
    const std::string_view name = s.name;
    const std::string_view last = last_name(name);
    if (last.size() == name.size()) return false;
    const std::string_view owner = name.substr(0, name.size() - last.size() - 2);
    return name.ends_with("::" + std::string(last)) && last_name(owner) == last;
}

/// A constructor whose type is in the list. `all`: what has the name in the
/// language of `def`.
bool is_constructor_of_type_in(
    const std::vector<Snapshot::SymbolHandle>& all, const EnhancedSymbol& def) {
    if (!is_constructor(def.symbol)) return false;
    const bool out_of_line = def.symbol.type != SymbolType::Constructor;
    return std::any_of(all.begin(), all.end(), [&](const auto& d) {
        if (is_constructor(d->symbol)) return false;
        if (out_of_line)
            return d->symbol.type == SymbolType::Class ||
                   d->symbol.type == SymbolType::Struct;
        return d->symbol.file_id == def.symbol.file_id &&
               d->symbol.line <= def.symbol.line &&
               d->symbol.end_line >= def.symbol.end_line;
    });
}

/// Code that a call of the name can run. What an interface or abstract class
/// declares is not, and a constructor is counted with its type. `all`: the
/// definitions of the name in the language of `def`.
bool is_implementation(const EnhancedSymbol& def,
                       const std::vector<Snapshot::SymbolHandle>& all) {
    return !def.symbol.declaration_only && !def.symbol.abstract_method &&
           !is_constructor_of_type_in(all, def);
}

/// What can take a use from another declaration of its name.
bool can_share_its_name(const Symbol& s) {
    return !s.is_local && s.type != SymbolType::Module &&
           s.type != SymbolType::Namespace && s.type != SymbolType::Impl;
}

/// The list has the body of this prototype: the two are one definition. A
/// stub in a test is not that body, because production calls stop at the
/// prototype.
bool has_body_in(const std::vector<Snapshot::SymbolHandle>& all,
                 const EnhancedSymbol& prototype, const Snapshot& snap,
                 FamilyLookup& family_of) {
    if (!prototype.symbol.is_prototype()) return false;
    const FileID file = prototype.symbol.file_id;
    if (snap.body_of_prototype(prototype, file) != prototype.id) return true;
    const LangFamily family = family_of(file);
    return std::any_of(all.begin(), all.end(), [&](const auto& d) {
        return !d->symbol.declaration_only &&
               d->symbol.name == prototype.symbol.name &&
               d->symbol.type == prototype.symbol.type &&
               d->receiver_type == prototype.receiver_type &&
               snap.can_reach_file(file, d->symbol.file_id) &&
               same_family(family_of(d->symbol.file_id), family);
    });
}

/// Every dynamic site has one implementation of the name in its language: a
/// call through an unknown receiver that means indexed code at all means it.
/// Such a site does not name the type, so for `Type::name` the other types
/// that have a `name` count too.
bool single_implementation(const Snapshot& snap, std::string_view name,
                           const Snapshot::CallersResult& result,
                           FamilyLookup& family_of) {
    if (result.dynamic.empty()) return false;
    std::vector<Snapshot::SymbolHandle> others;
    const std::string_view last = last_name(name);
    if (last != name) others = snap.find_callables_by_name(last);
    const auto& all = last != name ? others : result.definitions;

    absl::flat_hash_map<LangFamily, int> implementations;
    for (const auto& site : result.dynamic) {
        const LangFamily family = family_of(site.file_id);
        auto [it, fresh] = implementations.try_emplace(family, 0);
        if (fresh) {
            auto same = all;
            std::erase_if(same, [&](const auto& d) {
                return !same_family(family_of(d->symbol.file_id), family);
            });
            it->second = static_cast<int>(
                std::count_if(same.begin(), same.end(), [&](const auto& d) {
                    return is_implementation(*d, same);
                }));
        }
        if (it->second != 1) return false;
    }
    return true;
}

std::string counted(int n, const char* noun) {
    return std::to_string(n) + " " + noun + (n == 1 ? "" : "s");
}

/// The one line a reader may stop at, so it counts every kind of site: "0
/// callers" next to six dynamic sites reads as dead code.
std::string build_summary(std::string_view name, int callers, int confirmed,
                          int dynamic, bool probable, int unresolved,
                          int other_language, int declarations) {
    std::string out;
    if (confirmed > 0 || dynamic + unresolved == 0) {
        out = counted(callers, "caller") + ", " +
              counted(confirmed, "call site");
        if (dynamic + unresolved > 0) out += " confirmed";
    } else {
        out = "no confirmed caller";
    }
    if (dynamic > 0) {
        out += "; " +
               counted(dynamic, probable ? "probable call site"
                                         : "possible call site") +
               " (receiver type unknown; ";
        out += probable ? "the index has one implementation of "
                        : "the index has no single implementation of ";
        out += std::string(last_name(name)) + ")";
    }
    if (unresolved > 0) {
        out += "; " + counted(unresolved, "unresolved call site");
    }
    if (other_language > 0) {
        out += "; " + counted(other_language, "call site") +
               " of the same name in other languages left out";
    }
    if (declarations > 1) {
        out += "; " + counted(declarations, "declaration") + " named " +
               std::string(last_name(name)) +
               ", uses matched by name: they may belong to another one";
    }
    return out;
}

/// `typedef struct Node {} Node;` in C and C++: two symbols, one type.
bool is_typedef_of_type_in(const std::vector<Snapshot::SymbolHandle>& all,
                           const EnhancedSymbol& def, LangFamily family) {
    return family == LangFamily::kCFamily &&
           def.symbol.type == SymbolType::Type &&
           std::any_of(all.begin(), all.end(), [](const auto& d) {
               return d->symbol.type == SymbolType::Struct ||
                      d->symbol.type == SymbolType::Class ||
                      d->symbol.type == SymbolType::Enum;
           });
}

/// The declarations that share the name in the language of the sites; the most
/// of them where the sites are in several languages.
int declarations_behind(const Snapshot& snap, std::string_view name,
                        const Snapshot::CallersResult& result,
                        FamilyLookup& family_of,
                        const std::function<std::string(FileID)>& path_of) {
    absl::flat_hash_set<LangFamily> families;
    for (const auto* sites :
         {&result.confirmed, &result.dynamic, &result.unresolved}) {
        for (const CallSite& s : *sites) families.insert(family_of(s.file_id));
    }
    SharedNameCounter shared_names(snap, path_of);
    int most = 0;
    for (const LangFamily family : families) {
        most = std::max(most, shared_names.count(name, family));
    }
    return most;
}

}  // namespace

int SharedNameCounter::count(std::string_view name, LangFamily family) {
    auto [it, fresh] =
        by_name_.try_emplace(std::pair(std::string(last_name(name)), family));
    if (!fresh) return it->second;
    FamilyLookup family_of(path_of_);
    auto all = snap_.find_symbols_by_name(it->first.first);
    std::erase_if(all, [&](const auto& d) {
        return !can_share_its_name(d->symbol) ||
               !same_family(family_of(d->symbol.file_id), family);
    });
    it->second = static_cast<int>(
        std::count_if(all.begin(), all.end(), [&](const auto& d) {
            return !has_body_in(all, *d, snap_, family_of) &&
                   !is_constructor_of_type_in(all, *d) &&
                   !is_typedef_of_type_in(all, *d, family);
        }));
    return it->second;
}

int SharedNameCounter::count(const EnhancedSymbol& symbol) {
    if (!can_share_its_name(symbol.symbol)) return 1;
    return count(symbol.symbol.name,
                 language_info_for_path(path_of_(symbol.symbol.file_id)).family);
}

UnattributedCalls UnattributedCallCounter::count(const EnhancedSymbol& symbol) {
    const LangFamily family =
        language_info_for_path(path_of_(symbol.symbol.file_id)).family;
    auto [it, fresh] =
        by_name_.try_emplace(std::pair(symbol.symbol.name, family));
    ByName& found = it->second;
    if (fresh) {
        FamilyLookup family_of(path_of_);
        auto result = snap_.collect_callers(symbol.symbol.name);
        std::erase_if(result.definitions, [&](const auto& d) {
            return !same_family(family_of(d->symbol.file_id), family);
        });
        drop_other_languages(result, family_of);
        found.calls.dynamic = static_cast<int>(result.dynamic.size());
        found.calls.unresolved = static_cast<int>(result.unresolved.size());
        found.calls.probable = single_implementation(
            snap_, symbol.symbol.name, result, family_of);
        for (const CallSite& s : result.dynamic) {
            if (s.target != 0) ++found.to_declaration[s.target];
        }
    }
    UnattributedCalls out = found.calls;
    // Calls that resolve to this very declaration are in its incoming_refs.
    if (auto own = found.to_declaration.find(symbol.id);
        own != found.to_declaration.end())
        out.dynamic -= own->second;
    return out;
}

nlohmann::json build_callers_report(
    const Snapshot& snap, std::string_view name, int max_callers,
    const std::function<std::string(FileID)>& path_of) {
    FamilyLookup family_of(path_of);
    auto result = snap.collect_callers(name);
    const int other_language = drop_other_languages(result, family_of);
    const bool probable = single_implementation(snap, name, result, family_of);

    const int declarations =
        declarations_behind(snap, name, result, family_of, path_of);

    nlohmann::json out;
    out["symbol"] = std::string(name);

    nlohmann::json defs = nlohmann::json::array();
    for (const auto& d : result.definitions) {
        if (has_body_in(result.definitions, *d, snap, family_of)) continue;
        nlohmann::json j;
        j["name"] = d->symbol.name;
        j["type"] = std::string(to_string(d->symbol.type));
        j["file_path"] = path_of(d->symbol.file_id);
        j["line"] = d->symbol.line;
        ElementLevels::declaration(j, *d);
        defs.push_back(std::move(j));
    }
    out["definitions"] = std::move(defs);

    // Group confirmed sites by enclosing caller. Sites arrive sorted by
    // (file_id, line, column); groups re-sort by emitted path for
    // cross-machine determinism.
    // File-scope sites (caller == 0) group PER FILE — one shared key would
    // merge top-level callers across files into a single bogus group.
    absl::flat_hash_map<std::pair<SymbolID, FileID>, size_t> group_of;
    std::vector<CallerGroup> groups;
    groups.reserve(16);
    for (const auto& s : result.confirmed) {
        const FileID scope_file = s.caller == 0 ? s.file_id : FileID{};
        auto [it, inserted] =
            group_of.emplace(std::make_pair(s.caller, scope_file),
                             groups.size());
        if (inserted) {
            CallerGroup g;
            g.caller = s.caller;
            if (s.caller != 0) {
                if (auto h = snap.get_enhanced_symbol(s.caller)) {
                    g.caller_name = h->symbol.name;
                    g.caller_type = std::string(to_string(h->symbol.type));
                    g.file_path = path_of(h->symbol.file_id);
                    g.line = h->symbol.line;
                }
            }
            if (g.caller_name.empty()) {
                g.caller_name = "<file scope>";
                g.file_path = path_of(s.file_id);
                g.line = s.line;
            }
            groups.push_back(std::move(g));
        }
        groups[it->second].call_lines.push_back(s.line);
    }
    std::sort(groups.begin(), groups.end(),
              [](const CallerGroup& a, const CallerGroup& b) {
                  if (a.file_path != b.file_path)
                      return a.file_path < b.file_path;
                  if (a.line != b.line) return a.line < b.line;
                  return a.caller_name < b.caller_name;
              });

    const auto cap = static_cast<size_t>(std::max(max_callers, 1));
    const size_t shown = std::min(groups.size(), cap);

    nlohmann::json callers = nlohmann::json::array();
    for (size_t i = 0; i < shown; ++i) {
        auto& g = groups[i];
        nlohmann::json j;
        j["caller"] = std::move(g.caller_name);
        if (!g.caller_type.empty()) j["caller_type"] = g.caller_type;
        j["file_path"] = std::move(g.file_path);
        j["line"] = g.line;
        j["call_lines"] = g.call_lines;
        j["call_count"] = static_cast<int>(g.call_lines.size());
        callers.push_back(std::move(j));
    }
    out["callers"] = std::move(callers);
    out["total_callers"] = static_cast<int>(groups.size());
    out["total_call_sites"] = static_cast<int>(result.confirmed.size());
    out["truncated"] = shown < groups.size();
    out["summary"] = build_summary(
        name, static_cast<int>(groups.size()),
        static_cast<int>(result.confirmed.size()),
        static_cast<int>(result.dynamic.size()), probable,
        static_cast<int>(result.unresolved.size()), other_language,
        declarations);
    add_shared_name(out, declarations);
    if (other_language > 0) out["other_language_call_sites"] = other_language;

    // Unattributable sites, split and labeled — never mixed with confirmed.
    if (!result.dynamic.empty()) {
        out["dynamic_call_sites"] =
            build_site_list(snap, result.dynamic, cap, path_of);
        out["dynamic_count"] = static_cast<int>(result.dynamic.size());
        out["dynamic_certainty"] = probable ? "probable" : "possible";
    }
    if (!result.unresolved.empty()) {
        out["unresolved_call_sites"] =
            build_site_list(snap, result.unresolved, cap, path_of);
        out["unresolved_count"] = static_cast<int>(result.unresolved.size());
    }
    return out;
}

}  // namespace lci
