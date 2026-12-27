#include <lci/core/callers_report.h>

#include <algorithm>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>

#include <lci/language_map.h>

namespace lci {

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

/// Drops the unattributed sites of files in a language family that no
/// definition belongs to and returns how many it dropped: a TypeScript
/// `x.Move()` does not call a C# `Move`. Unknown families stay.
int drop_other_languages(
    Snapshot::CallersResult& result,
    const std::function<std::string(FileID)>& path_of) {
    absl::InlinedVector<LangFamily, 4> families;
    for (const auto& d : result.definitions) {
        const LangFamily f =
            language_info_for_path(path_of(d->symbol.file_id)).family;
        if (f == LangFamily::kUnknown) return 0;
        families.push_back(f);
    }
    if (families.empty()) return 0;

    int dropped = 0;
    for (auto* sites : {&result.dynamic, &result.unresolved}) {
        // Sites arrive sorted by file: one lookup per run of a file.
        FileID file{};
        bool keep = true;
        bool first = true;
        auto other = [&](const CallSite& s) {
            if (first || s.file_id != file) {
                first = false;
                file = s.file_id;
                const LangFamily f =
                    language_info_for_path(path_of(file)).family;
                keep = f == LangFamily::kUnknown ||
                       std::find(families.begin(), families.end(), f) !=
                           families.end();
            }
            return !keep;
        };
        auto tail = std::stable_partition(
            sites->begin(), sites->end(),
            [&](const CallSite& s) { return !other(s); });
        dropped += static_cast<int>(sites->end() - tail);
        sites->erase(tail, sites->end());
    }
    return dropped;
}

/// One implementation of the name in the index (interface and abstract
/// declarations do not count): a call through an unknown receiver that means
/// indexed code at all means that one.
bool single_implementation(const Snapshot::CallersResult& result) {
    return std::count_if(result.definitions.begin(), result.definitions.end(),
                         [](const auto& d) {
                             return !d->symbol.declaration_only;
                         }) == 1;
}

std::string counted(int n, const char* noun) {
    return std::to_string(n) + " " + noun + (n == 1 ? "" : "s");
}

/// The one line a reader may stop at, so it counts every kind of site: "0
/// callers" next to six dynamic sites reads as dead code.
std::string build_summary(std::string_view name, int callers, int confirmed,
                          int dynamic, bool probable, int unresolved,
                          int other_language) {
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
        out += probable ? "the index has one " : "the index has not just one ";
        out += std::string(name) + ")";
    }
    if (unresolved > 0) {
        out += "; " + counted(unresolved, "unresolved call site");
    }
    if (other_language > 0) {
        out += "; " + counted(other_language, "call site") +
               " of the same name in other languages left out";
    }
    return out;
}

}  // namespace

UnattributedCalls count_unattributed_calls(
    const Snapshot& snap, std::string_view name,
    const std::function<std::string(FileID)>& path_of) {
    auto result = snap.collect_callers(name);
    drop_other_languages(result, path_of);
    UnattributedCalls out;
    out.dynamic = static_cast<int>(result.dynamic.size());
    out.unresolved = static_cast<int>(result.unresolved.size());
    out.probable = single_implementation(result);
    return out;
}

nlohmann::json build_callers_report(
    const Snapshot& snap, std::string_view name, int max_callers,
    const std::function<std::string(FileID)>& path_of) {
    auto result = snap.collect_callers(name);
    const int other_language = drop_other_languages(result, path_of);
    const bool probable = single_implementation(result);

    nlohmann::json out;
    out["symbol"] = std::string(name);

    nlohmann::json defs = nlohmann::json::array();
    for (const auto& d : result.definitions) {
        nlohmann::json j;
        j["name"] = d->symbol.name;
        j["type"] = std::string(to_string(d->symbol.type));
        j["file_path"] = path_of(d->symbol.file_id);
        j["line"] = d->symbol.line;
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
        static_cast<int>(result.unresolved.size()), other_language);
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
