#include <lci/core/reference_tracker.h>

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <span>
#include <string>
#include <utility>

#include "reference_internal.h"

namespace lci {

namespace {

// get_symbol_at_line's preference among symbols covering one line: the
// narrower line span, and on equal spans the later start (the nested one).
bool covers_more_narrowly(const EnhancedSymbol& a, const EnhancedSymbol& b) {
    const int span_a = a.symbol.end_line - a.symbol.line;
    const int span_b = b.symbol.end_line - b.symbol.line;
    if (span_a != span_b) return span_a < span_b;
    return a.symbol.line > b.symbol.line;
}

}  // namespace

// ---------------------------------------------------------------------------
// TypeRelationships
// ---------------------------------------------------------------------------

bool TypeRelationships::has_relationships() const {
    return !implements.empty() || !implemented_by.empty() ||
           !extends.empty() || !extended_by.empty();
}

// ---------------------------------------------------------------------------
// ReferenceTracker::Snapshot - read-side query logic over frozen state
// ---------------------------------------------------------------------------

const StoredRef* ReferenceTracker::Snapshot::find_ref(uint64_t ref_id) const {
    const auto file_id = static_cast<FileID>(ref_id >> 32);
    const auto local = static_cast<uint32_t>(ref_id & 0xFFFFFFFFu);
    if (local == 0) return nullptr;
    auto it = refs_by_file.find(file_id);
    if (it == refs_by_file.end()) return nullptr;
    const auto& vec = it->second;
    if (local > vec.size()) return nullptr;
    const StoredRef& r = vec[local - 1];
    return r.dead ? nullptr : &r;
}

Reference ReferenceTracker::Snapshot::materialize_ref(
    FileID file_id, uint32_t local_id, const StoredRef& r) const {
    Reference out;
    out.id = (static_cast<uint64_t>(file_id) << 32) |
             static_cast<uint64_t>(local_id);
    out.source_symbol = r.source_symbol;
    out.target_symbol = r.target_symbol;
    out.file_id = file_id;
    out.line = r.line;
    out.column = r.column;
    out.type = r.type;
    out.strength = r.strength;
    out.ambiguous = r.ambiguous;
    out.foreign_receiver = r.foreign_receiver;
    out.never_member = r.never_member;
    out.type_position = r.type_position;
    out.call_arg_count = r.stored_arg_count();
    if (r.name_id < ref_names.size()) {
        out.referenced_name = ref_names[r.name_id];
    }
    return out;
}

namespace {

/// Interned-pool ids whose spelling is `name` or ends in ".name" (a
/// typed-receiver qualification). Shared by every same-name call query;
/// linear over the bounded name pool, query paths only.
absl::flat_hash_set<uint32_t> matching_ref_name_ids(
    const CowVector<std::string>& ref_names, std::string_view name,
    std::string_view required_receiver = {}) {
    absl::flat_hash_set<uint32_t> ids;
    if (name.empty()) return ids;
    for (size_t i = 0; i < ref_names.size(); ++i) {
        const std::string& n = ref_names[i];
        if (n == name) {
            ids.insert(static_cast<uint32_t>(i));
            continue;
        }
        if (n.size() > name.size() + 1 &&
            n[n.size() - name.size() - 1] == '.' &&
            std::string_view(n).substr(n.size() - name.size()) == name) {
            // Qualified spelling "Recv.name": with a required receiver, a
            // spelling naming ANOTHER receiver contradicts the query and is
            // excluded (bare spellings above cannot be disproven and pass).
            if (!required_receiver.empty()) {
                std::string_view recv(n.data(), n.size() - name.size() - 1);
                if (auto d = recv.rfind('.'); d != std::string_view::npos)
                    recv = recv.substr(d + 1);
                if (recv != required_receiver) continue;
            }
            ids.insert(static_cast<uint32_t>(i));
        }
    }
    return ids;
}

}  // namespace

int ReferenceTracker::Snapshot::count_unresolved_calls(
    std::string_view name) const {
    if (name.empty()) return 0;
    const auto ids = matching_ref_name_ids(ref_names, name);
    if (ids.empty()) return 0;
    int count = 0;
    for (const auto& [fid, vec] : refs_by_file) {
        for (const auto& r : vec) {
            if (r.dead || r.type != ReferenceType::Call) continue;
            if (r.target_symbol != 0) continue;
            if (ids.contains(r.name_id)) ++count;
        }
    }
    return count;
}

ReferenceTracker::Snapshot::SameNameCallStats
ReferenceTracker::Snapshot::classify_same_name_calls(
    std::string_view name) const {
    SameNameCallStats out;
    if (name.empty()) return out;
    const auto ids = matching_ref_name_ids(ref_names, name);
    if (ids.empty()) return out;
    for (const auto& [fid, vec] : refs_by_file) {
        for (const auto& r : vec) {
            if (r.dead || r.type != ReferenceType::Call) continue;
            if (!ids.contains(r.name_id)) continue;
            if (r.target_symbol != 0) {
                // Consistent with call_resolution_totals: a call resolved to
                // a bodiless DECLARATION (interface / abstract method spec)
                // is dynamic dispatch — the concrete implementation is
                // chosen at runtime. Skipping these undercounted `dynamic`
                // for every dead-code candidate reached through an
                // interface.
                const auto* tsym = symbols.get(r.target_symbol);
                if (tsym != nullptr && tsym->symbol.is_dispatched())
                    ++out.dynamic;
                continue;
            }
            if (r.foreign_receiver) ++out.dynamic;
            else ++out.unresolved;
        }
    }
    return out;
}

ReferenceTracker::Snapshot::CallResolutionTotals
ReferenceTracker::Snapshot::call_resolution_totals() const {
    CallResolutionTotals t;
    for (const auto& [fid, vec] : refs_by_file) {
        for (const auto& r : vec) {
            if (r.dead || r.type != ReferenceType::Call) continue;
            if (r.target_symbol != 0) {
                // A call that resolves to a bodiless DECLARATION (an interface
                // / abstract method spec) is still dynamic dispatch: the
                // concrete implementation is chosen at runtime. Only a call
                // to a real (bodied) function is statically pinned.
                const auto* tsym = symbols.get(r.target_symbol);
                if (tsym != nullptr && tsym->symbol.is_dispatched())
                    ++t.dynamic;
                else
                    ++t.resolved;
            } else if (r.foreign_receiver) {
                ++t.dynamic;
            } else {
                ++t.unresolved;
            }
        }
    }
    return t;
}

namespace {

bool call_site_less(const ReferenceTracker::Snapshot::CallSite& a,
                    const ReferenceTracker::Snapshot::CallSite& b) {
    if (a.file_id != b.file_id) return a.file_id < b.file_id;
    if (a.line != b.line) return a.line < b.line;
    return a.column < b.column;
}

}  // namespace

std::vector<ReferenceTracker::Snapshot::SymbolHandle>
ReferenceTracker::Snapshot::find_callables_by_name(
    std::string_view name) const {
    auto out = find_symbols_by_name(name);
    std::erase_if(out, [](const SymbolHandle& h) {
        return !is_callable_definition(h->symbol.type);
    });
    return out;
}

ReferenceTracker::Snapshot::CallersResult
ReferenceTracker::Snapshot::collect_callers(std::string_view name) const {
    CallersResult out;
    if (name.empty()) return out;

    // Definition candidates: exact name matches that are callable. Resolution
    // already decided targets, so confirmed matching is by target ID.
    absl::flat_hash_set<SymbolID> def_ids;
    out.definitions = find_callables_by_name(name);
    for (const auto& h : out.definitions) def_ids.insert(h->id);
    std::sort(out.definitions.begin(), out.definitions.end(),
              [](const SymbolHandle& a, const SymbolHandle& b) {
                  if (a->symbol.file_id != b->symbol.file_id)
                      return a->symbol.file_id < b->symbol.file_id;
                  return a->symbol.line < b->symbol.line;
              });

    // Unresolved sites are attributed by spelling: the query's LAST segment
    // exactly, or a qualified "Type.name" — same matching rule as
    // count_unresolved_calls / classify_same_name_calls. Using the tail lets
    // a qualified query (MasterIndex::update_file) still attribute
    // bare-spelled call sites; a qualified query's receiver additionally
    // EXCLUDES spellings that name a different receiver type.
    std::string_view tail = name;
    std::string_view receiver;
    if (auto pos = name.rfind("::"); pos != std::string_view::npos) {
        tail = name.substr(pos + 2);
        receiver = name.substr(0, pos);
    } else if (auto dot = name.rfind('.'); dot != std::string_view::npos) {
        tail = name.substr(dot + 1);
        receiver = name.substr(0, dot);
    }
    // Receiver comparison is by bare type name (last qualifier component).
    if (auto pos = receiver.rfind("::"); pos != std::string_view::npos)
        receiver = receiver.substr(pos + 2);
    if (auto dot = receiver.rfind('.'); dot != std::string_view::npos)
        receiver = receiver.substr(dot + 1);
    const auto name_ids = matching_ref_name_ids(ref_names, tail, receiver);

    for (const auto& [fid, vec] : refs_by_file) {
        for (const auto& r : vec) {
            if (r.dead || r.type != ReferenceType::Call) continue;
            CallSite site{fid, r.line, r.column, r.source_symbol,
                          r.target_symbol};
            if (r.target_symbol != 0) {
                if (!def_ids.contains(r.target_symbol)) continue;
                const auto* tsym = symbols.get(r.target_symbol);
                if (tsym != nullptr && tsym->symbol.is_dispatched()) {
                    // Runtime dispatch through an interface/abstract spec:
                    // never a confirmed static caller (consistent with
                    // call_resolution_totals). The site keeps the
                    // declaration as its target.
                    out.dynamic.push_back(site);
                } else {
                    out.confirmed.push_back(site);
                }
            } else if (name_ids.contains(r.name_id)) {
                (r.foreign_receiver ? out.dynamic : out.unresolved)
                    .push_back(site);
            }
        }
    }

    std::sort(out.confirmed.begin(), out.confirmed.end(), call_site_less);
    std::sort(out.dynamic.begin(), out.dynamic.end(), call_site_less);
    std::sort(out.unresolved.begin(), out.unresolved.end(), call_site_less);
    return out;
}

int ReferenceTracker::Snapshot::count_dynamic_calls_out(
    SymbolID symbol_id) const {
    auto it = outgoing_refs.find(symbol_id);
    if (it == outgoing_refs.end()) return 0;
    int n = 0;
    for (uint64_t rid : it->second) {
        const StoredRef* r = find_ref(rid);
        if (r == nullptr || r->type != ReferenceType::Call) continue;
        if (r->target_symbol == 0 && r->foreign_receiver) ++n;
    }
    return n;
}

size_t ReferenceTracker::Snapshot::live_ref_count() const {
    size_t n = 0;
    for (const auto& [fid, vec] : refs_by_file) {
        for (const auto& r : vec) {
            if (!r.dead) ++n;
        }
    }
    return n;
}

int ReferenceTracker::Snapshot::caller_count(SymbolID symbol_id) const {
    auto it = incoming_refs.find(symbol_id);
    if (it == incoming_refs.end()) return 0;
    const auto* sym = symbols.get(symbol_id);
    const int def_line = sym != nullptr ? sym->symbol.line : 0;
    int n = 0;
    for (uint64_t rid : it->second) {
        const StoredRef* r = find_ref(rid);
        if (r == nullptr) continue;
        // A symbol that names itself on its definition line has no caller
        // there; a recursive call on another line counts.
        if (r->source_symbol == symbol_id && r->line == def_line) continue;
        ++n;
    }
    return n;
}

std::vector<Reference> ReferenceTracker::Snapshot::get_references_by_id(
    std::span<const uint64_t> ref_ids) const {
    std::vector<Reference> result;
    result.reserve(ref_ids.size());
    for (uint64_t id : ref_ids) {
        if (const StoredRef* r = find_ref(id)) {
            result.push_back(materialize_ref(
                static_cast<FileID>(id >> 32),
                static_cast<uint32_t>(id & 0xFFFFFFFFu), *r));
        }
    }
    return result;
}

std::vector<ReferenceTracker::Snapshot::SymbolHandle>
ReferenceTracker::Snapshot::find_symbols_by_name(std::string_view name) const {
    const auto exact = symbols.get_symbols_by_name(name);
    const auto members = symbols.get_members_by_last_name(name);
    std::vector<SymbolHandle> result;
    std::vector<SymbolHandle> declared;
    result.reserve(exact.size() + members.size());
    for (const auto ids : {exact, members}) {
        for (SymbolID id : ids) {
            if (const auto* s = symbols.get(id)) {
                (s->symbol.declaration_only ? declared : result)
                    .emplace_back(shared_from_this(), s);
            }
        }
    }
    result.insert(result.end(), std::make_move_iterator(declared.begin()),
                  std::make_move_iterator(declared.end()));
    return result;
}

std::vector<Reference> ReferenceTracker::Snapshot::get_symbol_references(
    SymbolID symbol_id, std::string_view direction) const {
    std::vector<uint64_t> ref_ids;

    const bool want_incoming =
        direction == "incoming" || direction == "both" ||
        (direction != "outgoing");
    const bool want_outgoing =
        direction == "outgoing" || direction == "both" ||
        (direction != "incoming");

    if (want_incoming) {
        if (auto it = incoming_refs.find(symbol_id);
            it != incoming_refs.end()) {
            ref_ids.insert(ref_ids.end(), it->second.begin(),
                           it->second.end());
        }
    }
    if (want_outgoing) {
        if (auto it = outgoing_refs.find(symbol_id);
            it != outgoing_refs.end()) {
            ref_ids.insert(ref_ids.end(), it->second.begin(),
                           it->second.end());
        }
    }

    return get_references_by_id(ref_ids);
}

ReferenceTracker::Snapshot::SymbolHandle
ReferenceTracker::Snapshot::get_enhanced_symbol(
    SymbolID symbol_id) const {
    const auto* symbol = symbols.get(symbol_id);
    if (symbol == nullptr) return {};
    return {shared_from_this(), symbol};
}

std::vector<ReferenceTracker::Snapshot::SymbolHandle>
ReferenceTracker::Snapshot::get_file_enhanced_symbols(FileID file_id) const {
    auto ids = symbols.get_symbols_by_file(file_id);
    std::vector<SymbolHandle> result;
    result.reserve(ids.size());
    for (SymbolID id : ids) {
        if (const auto* s = symbols.get(id)) {
            result.emplace_back(shared_from_this(), s);
        }
    }
    return result;
}

ReferenceTracker::Snapshot::SymbolHandle
ReferenceTracker::Snapshot::find_symbol_by_name(
    std::string_view name) const {
    auto ids = symbols.get_symbols_by_name(name);
    if (ids.empty()) return nullptr;
    return get_enhanced_symbol(ids[0]);
}

ReferenceTracker::Snapshot::SymbolHandle
ReferenceTracker::Snapshot::find_symbol_by_file_and_name(
    FileID file_id, std::string_view name) const {
    auto ids = symbols.get_symbols_by_name(name);
    for (SymbolID id : ids) {
        if (const auto* s = symbols.get(id)) {
            if (s->symbol.file_id == file_id) {
                return {shared_from_this(), s};
            }
        }
    }
    return nullptr;
}

ReferenceTracker::Snapshot::SymbolHandle
ReferenceTracker::Snapshot::get_symbol_at_line(
    FileID file_id, int line) const {
    // Innermost covering symbol: the narrowest line span, and on a tie the
    // later start (the nested one). Returning the first covering symbol in
    // file order picked the outermost container, so every C++ hit inside
    // `namespace lci { ... }` resolved to the namespace. Variables (C/C++
    // locals and parameters are Variable symbols) never shadow an enclosing
    // container; one is returned only when nothing else covers the line.
    const EnhancedSymbol* best = nullptr;
    const EnhancedSymbol* best_variable = nullptr;
    for (SymbolID sid : symbols.get_symbols_by_file(file_id)) {
        const auto* s = symbols.get(sid);
        if (s == nullptr || s->symbol.line > line || line > s->symbol.end_line) {
            continue;
        }
        if (s->symbol.type == SymbolType::Variable) {
            if (best_variable == nullptr ||
                covers_more_narrowly(*s, *best_variable)) {
                best_variable = s;
            }
        } else if (best == nullptr || covers_more_narrowly(*s, *best)) {
            best = s;
        }
    }
    if (best == nullptr) best = best_variable;
    if (best == nullptr) return nullptr;
    return {shared_from_this(), best};
}

std::vector<const EnhancedSymbol*>
ReferenceTracker::Snapshot::innermost_symbol_by_line(FileID file_id) const {
    // Same pick as get_symbol_at_line, by painting: each symbol paints its
    // line span, painted so that the one get_symbol_at_line would choose
    // paints last. Within a class that is narrowest last (covers_more_narrowly)
    // and, on a full tie, the earliest in file order last, because the scan
    // keeps the first of equals. Variables paint first so any container
    // covering the line overwrites them.
    struct Painter {
        const EnhancedSymbol* sym;
        size_t file_order;
    };
    std::vector<Painter> painters;
    int max_line = 0;
    size_t order = 0;
    for (SymbolID sid : symbols.get_symbols_by_file(file_id)) {
        const auto* s = symbols.get(sid);
        ++order;
        if (s == nullptr || s->symbol.end_line < s->symbol.line ||
            s->symbol.end_line < 0) {
            continue;
        }
        painters.push_back({s, order});
        max_line = std::max(max_line, s->symbol.end_line);
    }
    if (painters.empty()) return {};
    std::sort(painters.begin(), painters.end(),
              [](const Painter& a, const Painter& b) {
                  const bool var_a = a.sym->symbol.type == SymbolType::Variable;
                  const bool var_b = b.sym->symbol.type == SymbolType::Variable;
                  if (var_a != var_b) return var_a;
                  if (covers_more_narrowly(*b.sym, *a.sym)) return true;
                  if (covers_more_narrowly(*a.sym, *b.sym)) return false;
                  return a.file_order > b.file_order;
              });
    std::vector<const EnhancedSymbol*> by_line(
        static_cast<size_t>(max_line) + 1, nullptr);
    for (const Painter& p : painters) {
        const int first = std::max(p.sym->symbol.line, 0);
        for (int l = first; l <= p.sym->symbol.end_line; ++l) {
            by_line[static_cast<size_t>(l)] = p.sym;
        }
    }
    return by_line;
}

// -- Query methods -----------------------------------------------------------

std::vector<Reference> ReferenceTracker::get_symbol_references(
    SymbolID symbol_id, std::string_view direction) const {
    return load_snapshot()->get_symbol_references(symbol_id, direction);
}

std::vector<Reference> ReferenceTracker::get_file_references(
    FileID file_id) const {
    auto snap = load_snapshot();
    auto file_syms = snap->symbols.get_symbols_by_file(file_id);
    std::vector<uint64_t> ref_ids;

    for (SymbolID sym_id : file_syms) {
        if (auto it = snap->outgoing_refs.find(sym_id);
            it != snap->outgoing_refs.end()) {
            ref_ids.insert(ref_ids.end(), it->second.begin(),
                           it->second.end());
        }
        if (auto it = snap->incoming_refs.find(sym_id);
            it != snap->incoming_refs.end()) {
            ref_ids.insert(ref_ids.end(), it->second.begin(),
                           it->second.end());
        }
    }

    return snap->get_references_by_id(ref_ids);
}

std::vector<Reference> ReferenceTracker::get_all_references() const {
    auto snap = load_snapshot();
    std::vector<Reference> out;
    out.reserve(snap->live_ref_count());
    snap->for_each_live_ref([&](FileID fid, uint32_t local,
                                const StoredRef& ref) {
        out.push_back(snap->materialize_ref(fid, local, ref));
    });
    return out;
}

// -- Type relationship queries -----------------------------------------------

std::vector<SymbolID> ReferenceTracker::get_implementors(
    SymbolID interface_id) const {
    return get_symbols_by_ref_type(interface_id, true,
                                    ReferenceType::Implements);
}

std::vector<SymbolID> ReferenceTracker::get_implemented_interfaces(
    SymbolID type_id) const {
    return get_symbols_by_ref_type(type_id, false,
                                    ReferenceType::Implements);
}

std::vector<SymbolID> ReferenceTracker::get_base_types(
    SymbolID type_id) const {
    return get_symbols_by_ref_type(type_id, false, ReferenceType::Extends);
}

std::vector<SymbolID> ReferenceTracker::get_derived_types(
    SymbolID base_id) const {
    return get_symbols_by_ref_type(base_id, true, ReferenceType::Extends);
}

TypeRelationships ReferenceTracker::get_type_relationships(
    SymbolID symbol_id) const {
    return load_snapshot()->get_type_relationships(symbol_id);
}

TypeRelationships ReferenceTracker::Snapshot::get_type_relationships(
    SymbolID symbol_id) const {
    const auto linked = [&](bool incoming, ReferenceType type) {
        return get_symbols_by_ref_type(symbol_id, incoming, type);
    };
    return TypeRelationships{
        .implements = linked(false, ReferenceType::Implements),
        .implemented_by = linked(true, ReferenceType::Implements),
        .extends = linked(false, ReferenceType::Extends),
        .extended_by = linked(true, ReferenceType::Extends),
    };
}

// -- Call graph utilities ----------------------------------------------------

std::vector<std::string> ReferenceTracker::get_callee_names(
    SymbolID symbol_id) const {
    return load_snapshot()->get_callee_names(symbol_id);
}

std::vector<std::string>
ReferenceTracker::Snapshot::get_callee_names(SymbolID symbol_id) const {
    auto refs = get_symbol_references(symbol_id, "outgoing");
    absl::flat_hash_map<std::string, bool> seen;
    std::vector<std::string> result;
    for (const auto& ref : refs) {
        if (ref.type == ReferenceType::Call && !ref.referenced_name.empty()) {
            if (!seen.contains(ref.referenced_name)) {
                seen[ref.referenced_name] = true;
                result.push_back(ref.referenced_name);
            }
        }
    }
    return result;
}

std::vector<std::string> ReferenceTracker::get_caller_names(
    SymbolID symbol_id) const {
    return load_snapshot()->get_caller_names(symbol_id);
}

std::vector<std::string>
ReferenceTracker::Snapshot::get_caller_names(SymbolID symbol_id) const {
    auto refs = get_symbol_references(symbol_id, "incoming");
    absl::flat_hash_map<SymbolID, bool> seen;
    std::vector<std::string> result;
    for (const auto& ref : refs) {
        if (ref.type == ReferenceType::Call && ref.source_symbol != 0) {
            if (!seen.contains(ref.source_symbol)) {
                if (const auto* src = symbols.get(ref.source_symbol)) {
                    seen[ref.source_symbol] = true;
                    // Anonymous callers (closures / func literals) have an empty
                    // symbol name; surface a readable label instead of a blank
                    // entry so a list of callers is legible.
                    result.push_back(src->symbol.name.empty()
                                         ? "<anonymous>"
                                         : src->symbol.name);
                }
            }
        }
    }
    return result;
}

std::vector<SymbolID> ReferenceTracker::get_callee_symbols(
    SymbolID symbol_id) const {
    auto refs = load_snapshot()->get_symbol_references(symbol_id, "outgoing");
    absl::flat_hash_map<SymbolID, bool> seen;
    std::vector<SymbolID> result;
    for (const auto& ref : refs) {
        if (ref.type == ReferenceType::Call && ref.target_symbol != 0) {
            if (!seen.contains(ref.target_symbol)) {
                seen[ref.target_symbol] = true;
                result.push_back(ref.target_symbol);
            }
        }
    }
    return result;
}

std::vector<SymbolID> ReferenceTracker::get_outgoing_target_symbols(
    SymbolID symbol_id) const {
    return load_snapshot()->get_outgoing_target_symbols(symbol_id);
}

std::vector<SymbolID>
ReferenceTracker::Snapshot::get_outgoing_target_symbols(SymbolID symbol_id) const {
    auto refs = get_symbol_references(symbol_id, "outgoing");
    std::vector<SymbolID> result;
    result.reserve(refs.size());
    for (const auto& ref : refs) {
        if (ref.target_symbol != 0) result.push_back(ref.target_symbol);
    }
    return result;
}

std::vector<SymbolID> ReferenceTracker::get_caller_symbols(
    SymbolID symbol_id) const {
    return load_snapshot()->get_caller_symbols(symbol_id);
}

std::vector<SymbolID>
ReferenceTracker::Snapshot::get_caller_symbols(SymbolID symbol_id) const {
    auto refs = get_symbol_references(symbol_id, "incoming");
    absl::flat_hash_map<SymbolID, bool> seen;
    std::vector<SymbolID> result;
    for (const auto& ref : refs) {
        if (ref.type == ReferenceType::Call && ref.source_symbol != 0) {
            if (!seen.contains(ref.source_symbol)) {
                seen[ref.source_symbol] = true;
                result.push_back(ref.source_symbol);
            }
        }
    }
    return result;
}

FunctionTreeNode ReferenceTracker::build_function_tree(
    SymbolID symbol_id, int max_depth,
    const std::function<bool(const EnhancedSymbol&)>& leave_out) const {
    auto snap = load_snapshot();
    absl::flat_hash_set<SymbolID> visited;
    return build_tree_node(*snap, symbol_id, 0, max_depth, leave_out, visited);
}

// -- Statistics ---------------------------------------------------------------

ReferenceStats ReferenceTracker::get_reference_stats() const {
    return load_snapshot()->stats;
}

bool ReferenceTracker::has_relationships() const {
    auto snap = load_snapshot();
    return !snap->incoming_refs.empty() || !snap->outgoing_refs.empty() ||
           snap->stats.total_references > 0;
}

std::vector<SymbolID> ReferenceTracker::get_symbols_by_ref_type(
    SymbolID symbol_id, bool incoming, ReferenceType ref_type) const {
    return load_snapshot()->get_symbols_by_ref_type(symbol_id, incoming,
                                                    ref_type);
}

std::vector<SymbolID> ReferenceTracker::Snapshot::get_symbols_by_ref_type(
    SymbolID symbol_id, bool incoming, ReferenceType ref_type) const {
    const auto& ref_map = incoming ? incoming_refs : outgoing_refs;

    auto it = ref_map.find(symbol_id);
    if (it == ref_map.end()) return {};

    absl::flat_hash_map<SymbolID, bool> seen;
    std::vector<SymbolID> result;

    for (uint64_t ref_id : it->second) {
        const StoredRef* ref_ptr = find_ref(ref_id);
        if (ref_ptr == nullptr) continue;
        const auto& ref = *ref_ptr;
        if (ref.type != ref_type) continue;

        SymbolID target = incoming ? ref.source_symbol : ref.target_symbol;
        if (target == 0 || seen.contains(target)) continue;
        seen[target] = true;
        result.push_back(target);
    }

    return result;
}

std::vector<SymbolID> ReferenceTracker::unnamed_functions_in(
    const Snapshot& s, const EnhancedSymbol& outer) {
    const auto is_function = [](const Symbol& sym) {
        return sym.type == SymbolType::Function ||
               sym.type == SymbolType::Method;
    };
    const auto place = [](const Symbol& sym) {
        return std::pair(sym.line, sym.column);
    };
    const auto holds = [&](const Symbol& a, const Symbol& b) {
        return place(a) < place(b) &&
               std::pair(b.end_line, b.end_column) <=
                   std::pair(a.end_line, a.end_column);
    };
    std::vector<SymbolID> found;
    if (!is_function(outer.symbol) || outer.symbol.name.empty()) return found;
    std::vector<const Symbol*> named;
    for (SymbolID id : s.symbols.get_symbols_by_file(outer.symbol.file_id)) {
        const auto* sym = s.symbols.get(id);
        if (sym == nullptr || !is_function(sym->symbol) ||
            !holds(outer.symbol, sym->symbol)) {
            continue;
        }
        if (sym->symbol.name.empty()) {
            found.push_back(id);
        } else {
            named.push_back(&sym->symbol);
        }
    }
    // What a named function inside holds belongs to that one.
    std::erase_if(found, [&](SymbolID id) {
        const Symbol& literal = s.symbols.get(id)->symbol;
        return std::any_of(named.begin(), named.end(), [&](const Symbol* n) {
            return holds(*n, literal);
        });
    });
    std::sort(found.begin(), found.end(), [&](SymbolID a, SymbolID b) {
        return place(s.symbols.get(a)->symbol) <
               place(s.symbols.get(b)->symbol);
    });
    return found;
}

FunctionTreeNode ReferenceTracker::build_tree_node(
    const Snapshot& s, SymbolID symbol_id, int depth, int max_depth,
    const std::function<bool(const EnhancedSymbol&)>& leave_out,
    absl::flat_hash_set<SymbolID>& visited) const {

    FunctionTreeNode node;
    const auto* sym = s.symbols.get(symbol_id);
    if (sym == nullptr) return node;
    visited.insert(symbol_id);

    node.name = sym->symbol.name;
    node.symbol_id = symbol_id;
    node.file_id = sym->symbol.file_id;
    node.line = sym->symbol.line;

    const auto name_once = [](std::vector<std::string>& names,
                              std::string_view name) {
        if (std::find(names.begin(), names.end(), name) == names.end()) {
            names.emplace_back(name);
        }
    };
    absl::flat_hash_set<SymbolID> own_children;
    auto calls = s.get_symbol_references(symbol_id, "outgoing");
    for (SymbolID literal : unnamed_functions_in(s, *sym)) {
        const auto more = s.get_symbol_references(literal, "outgoing");
        calls.insert(calls.end(), more.begin(), more.end());
    }
    for (const auto& ref : calls) {
        if (ref.type != ReferenceType::Call) continue;
        const auto* callee = s.symbols.get(ref.target_symbol);
        if (callee == nullptr) {
            name_once(node.unplaced_calls, ref.referenced_name);
        } else if (leave_out && leave_out(*callee)) {
            name_once(node.excluded, callee->symbol.name);
        } else if (depth >= max_depth) {
            name_once(node.below_max_depth, callee->symbol.name);
        } else if (visited.contains(ref.target_symbol)) {
            if (!own_children.contains(ref.target_symbol)) {
                name_once(node.shown_elsewhere, callee->symbol.name);
            }
        } else {
            own_children.insert(ref.target_symbol);
            node.children.push_back(build_tree_node(
                s, ref.target_symbol, depth + 1, max_depth, leave_out, visited));
        }
    }
    return node;
}

}  // namespace lci
