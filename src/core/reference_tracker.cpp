#include <lci/core/reference_tracker.h>

#include <absl/container/inlined_vector.h>
#include <lci/path_classifier.h>  // canonical test/example/vendored tagging

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <iterator>
#include <numeric>
#include <span>
#include <string>
#include <utility>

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

ReferenceTracker::LangFamily language_family_for_path(std::string_view path);
bool is_low_quality_path(const PathAttrRegistry& registry,
                         std::string_view path);
uint64_t dir_hash_of_path(std::string_view path);
std::string dir_base_of_path(std::string_view path);
std::string file_stem_of_path(std::string_view path);
}  // namespace

// FNV-1a constants for 64-bit hash.
static constexpr uint64_t kFnvOffset64 = 14695981039346656037ULL;
static constexpr uint64_t kFnvPrime64 = 1099511628211ULL;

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

namespace {
/// Mutable twin of Snapshot::find_ref for write-side mutations. Returns
/// the slot even when tombstoned is false-only (id != 0 checked), same
/// decode as the read side.
StoredRef* find_mutable_ref(ReferenceTracker::Snapshot& s, uint64_t ref_id) {
    const auto file_id = static_cast<FileID>(ref_id >> 32);
    const auto local = static_cast<uint32_t>(ref_id & 0xFFFFFFFFu);
    if (local == 0) return nullptr;
    std::vector<StoredRef>* refs = s.refs_by_file.find_mutable(file_id);
    if (refs == nullptr || local > refs->size()) return nullptr;
    StoredRef& r = (*refs)[local - 1];
    return r.dead ? nullptr : &r;
}
}  // namespace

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

/// True when a symbol of this type can be the callee of a Call reference:
/// functions/methods/constructors, plus type-like symbols (constructor
/// calls resolve to the type). Variables/fields/parameters that merely
/// share the name are not callable definitions.
bool is_callable_definition(SymbolType t) {
    switch (t) {
        case SymbolType::Function:
        case SymbolType::Method:
        case SymbolType::Constructor:
        case SymbolType::Class:
        case SymbolType::Struct:
        case SymbolType::Interface:
        case SymbolType::Type:
        case SymbolType::Trait:
        case SymbolType::Record:
        case SymbolType::Enum:
            return true;
        default:
            return false;
    }
}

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

// ---------------------------------------------------------------------------
// ReferenceTracker
// ---------------------------------------------------------------------------

ReferenceTracker::ReferenceTracker(SymbolLocationIndex* location_index)
    : symbol_location_index_(location_index) {
    snapshot_.store(std::make_shared<const Snapshot>(),
                    std::memory_order_release);
}

std::shared_ptr<const ReferenceTracker::Snapshot>
ReferenceTracker::load_snapshot() const {
    return snapshot_.load(std::memory_order_acquire);
}

template <class Fn>
void ReferenceTracker::write_snapshot(Fn&& fn) {
    std::lock_guard<std::mutex> lk(write_mu_);
    if (staging_) {
        // Bulk window: mutate the private unpublished snapshot in place;
        // a single publish happens in set_bulk_indexing(false).
        fn(*staging_);
        return;
    }
    auto next = std::make_shared<Snapshot>(
        *snapshot_.load(std::memory_order_acquire));
    fn(*next);
    snapshot_.store(std::move(next), std::memory_order_release);
}

void ReferenceTracker::set_bulk_indexing(bool enabled) {
    bulk_indexing.store(enabled ? 1 : 0, std::memory_order_release);
    set_staged_writes(enabled);
}

void ReferenceTracker::set_staged_writes(bool enabled) {
    std::lock_guard<std::mutex> lk(write_mu_);
    if (enabled) {
        if (!staging_) {
            staging_ = std::make_shared<Snapshot>(
                *snapshot_.load(std::memory_order_acquire));
        }
    } else if (staging_) {
        snapshot_.store(std::move(staging_), std::memory_order_release);
        staging_ = nullptr;
    }
}

void ReferenceTracker::set_counts_wait(bool on) {
    write_snapshot([&](Snapshot& s) {
        if (!on && counts_due_) update_reference_stats(s);
        counts_due_ = false;
        counts_wait_ = on;
    });
}

void ReferenceTracker::clear() {
    std::lock_guard<std::mutex> lk(write_mu_);
    import_data_.clear();
    reference_cache_.clear();
    // Reset the name intern table WITH the pool (a fresh snapshot has an
    // empty pool; the table must never point past it). The pass-end memo
    // clear below deliberately does NOT touch this table -- pool ids stay
    // valid across passes, and keeping the table is what makes re-indexed
    // files reuse existing pool entries instead of appending duplicates.
    ref_name_ids_.clear();
    scope_chain_cache_.clear();
    file_resolution_meta_.clear();
    field_types_by_file_.clear();
    field_types_ = nullptr;
    // next_symbol_id_ is deliberately NOT reset: symbol ids must be
    // monotonic across generations for the same reason FileIDs are
    // (file_content_store.cpp). A client holding an encode_symbol_id
    // value across a reindex must resolve it to its own symbol or to
    // nothing -- never to whichever symbol re-drew the number.
    next_ref_id_ = 1;
    counts_wait_ = false;
    counts_due_ = false;
    import_resolver_.clear();
    if (staging_) {
        staging_ = std::make_shared<Snapshot>();
    } else {
        snapshot_.store(std::make_shared<const Snapshot>(),
                        std::memory_order_release);
    }
}

// -- File processing ---------------------------------------------------------

std::vector<EnhancedSymbol> ReferenceTracker::process_file(
    FileID file_id, std::string_view path,
    std::span<const Symbol> symbols,
    std::span<const Reference> references,
    std::span<const ScopeInfo> scopes,
    std::span<const FieldType> field_types) {

    std::vector<EnhancedSymbol> enhanced;
    enhanced.reserve(symbols.size());

    if (!field_types.empty()) {
        field_types_by_file_[file_id].assign(field_types.begin(),
                                             field_types.end());
        field_types_ = nullptr;
    } else if (field_types_by_file_.erase(file_id) != 0) {
        field_types_ = nullptr;
    }
    const bool low_quality =
        (file_resolution_meta_[file_id] = resolution_meta(path)).low_quality;

    write_snapshot([&](Snapshot& s) {
        if (low_quality) {
            s.low_quality_files[file_id] = true;
        } else {
            s.low_quality_files.erase(file_id);
        }
        s.scopes_by_file[file_id].assign(scopes.begin(), scopes.end());

        for (const auto& sym : symbols) {
            SymbolID id = next_symbol_id_++;
            // scope_chain lives ONLY on the EnhancedSymbol. A parallel
            // symbol_scopes map used to hold a second deep copy (~9 MB of
            // strings on packages/next alone) with zero readers.
            auto scope_chain = build_symbol_scope_chain(sym, scopes);

            Symbol sm = sym;
            sm.file_id = file_id;

            // A function-local variable is never API surface, whatever the
            // language or spelling: compute_is_exported's default branch
            // (C/C++, Java, Kotlin, Rust, C#, PHP, Zig) assumes exported
            // for everything since it looks only at path + name. The
            // extractor marks locals from the syntax tree; the scope chain
            // covers symbols that come without the mark.
            sm.is_local =
                sm.is_local ||
                (sm.type == SymbolType::Variable && !scope_chain.empty() &&
                 (scope_chain.back().type == ScopeType::Function ||
                  scope_chain.back().type == ScopeType::Method));

            // Declared visibility beats the name heuristic: a `private
            // function` is not API whatever its spelling (before the
            // extractor wrote visibility, every PHP/C#/Java private method
            // counted as exported).
            bool is_exported =
                sm.is_local ||
                        sm.visibility == SymbolVisibility::Private ||
                        sm.visibility == SymbolVisibility::Protected ||
                        sm.visibility == SymbolVisibility::Internal
                    ? false
                    : compute_is_exported(path, sm.name);

            EnhancedSymbol es;
            es.symbol = std::move(sm);
            es.id = id;
            es.scope_chain = std::move(scope_chain);
            es.is_exported = is_exported;
            // Mirror the extractor's per-symbol parameter count onto the
            // enhanced field every params sort/filter reads (this field had
            // no writer at all before — sorts ranked all-zeros).
            es.parameter_count = es.symbol.parameter_count;

            s.symbols.set(id, es);

            enhanced.push_back(std::move(es));
        }

        // Store references for later processing, in the slim storage
        // shape. Local id = position + 1, assigned by construction (the
        // caller's ids are untrusted -- tests pass id 0); id and file_id
        // are never stored, they ARE the slot address. Names intern into
        // the snapshot pool: every repeat of a name across the corpus
        // costs 4 bytes.
        {
            auto& vec = s.refs_by_file[file_id];
            vec.clear();
            vec.reserve(references.size());
            for (const auto& ref : references) {
                StoredRef r;
                r.source_symbol = ref.source_symbol;
                r.target_symbol = ref.target_symbol;
                r.line = ref.line;
                r.column = ref.column;
                r.type = ref.type;
                r.strength = ref.strength;
                r.ambiguous = ref.ambiguous;
                r.foreign_receiver = ref.foreign_receiver;
                r.never_member = ref.never_member;
                r.type_position = ref.type_position;
                r.arg_count_p1 = StoredRef::encode_arg_count(
                    ref.call_arg_count) & 0xF;
                r.name_id = intern_ref_name(s, ref.referenced_name);
                vec.push_back(r);
            }
        }
    });

    return enhanced;
}

namespace {
std::string derive_receiver_type(const EnhancedSymbol& es);
}  // namespace

ReferenceTracker::FileResolutionMeta ReferenceTracker::resolution_meta(
    std::string_view path) const {
    return {language_family_for_path(path),
            is_low_quality_path(attr_registry(), path), dir_hash_of_path(path),
            dir_base_of_path(path), file_stem_of_path(path)};
}

void ReferenceTracker::collect_field_types() {
    if (field_types_ != nullptr) return;
    std::vector<FileID> files;
    files.reserve(field_types_by_file_.size());
    for (const auto& [file, types] : field_types_by_file_) files.push_back(file);
    std::sort(files.begin(), files.end());
    auto all = std::make_shared<FieldTypes>();
    for (const FileID file : files) {
        for (const FieldType& of : field_types_by_file_.find(file)->second) {
            if (!of.owner.empty() && !of.field.empty() && !of.type.empty()) {
                (*all)[of.owner][of.field] = of.type;
            }
        }
    }
    field_types_ = std::move(all);
}

namespace {

/// The symbols of a file say which folder it is in. ScopeInfo::full_path keeps
/// the path that was parsed: nothing shows it or decides by it.
void rename_folder_scope(SymbolStore& symbols, FileID file,
                         const std::string& name) {
    absl::flat_hash_map<const void*, ScopeChain> renamed;
    for (SymbolID id : symbols.get_symbols_by_file(file)) {
        const ScopeChain& chain = symbols.get(id)->scope_chain;
        if (chain.empty() || chain.front().type != ScopeType::Folder) continue;
        ScopeChain& now = renamed[chain.storage_key()];
        if (now.empty()) {
            auto scopes = std::make_shared<std::vector<ScopeInfo>>(
                chain.begin(), chain.end());
            scopes->front().name = name;
            now = ScopeChain(std::move(scopes));
        }
        symbols.get_mutable(id)->scope_chain = now;
    }
}

}  // namespace

bool ReferenceTracker::copy_from(
    const ReferenceTracker& other,
    const std::function<std::string(FileID)>& path_of) {
    std::lock_guard<std::mutex> lk(write_mu_);
    import_resolver_ = other.import_resolver_;
    import_data_.clear();
    reference_cache_.clear();
    scope_chain_cache_.clear();
    ref_name_ids_ = other.ref_name_ids_;
    field_types_by_file_ = other.field_types_by_file_;
    field_types_ = other.field_types_;
    file_resolution_meta_.clear();
    file_resolution_meta_.reserve(other.file_resolution_meta_.size());
    bool same_bindings = true;
    std::vector<FileID> in_renamed_folder;
    for (const auto& [file, meta] : other.file_resolution_meta_) {
        const FileResolutionMeta& here = file_resolution_meta_[file] =
            resolution_meta(path_of(file));
        // The name of the checkout is the package of the Go files in it.
        same_bindings &= here.low_quality == meta.low_quality &&
                         (here.dir_base == meta.dir_base ||
                          here.language_family != LangFamily::kGo);
        if (here.dir_base != meta.dir_base) in_renamed_folder.push_back(file);
    }
    // Ids stay unique over the life of an index: see clear().
    next_symbol_id_ = std::max(next_symbol_id_, other.next_symbol_id_);
    next_ref_id_ = other.next_ref_id_;
    auto copy = std::make_shared<Snapshot>(*other.load_snapshot());
    if (!same_bindings) {
        copy->low_quality_files.clear();
        for (const auto& [file, meta] : file_resolution_meta_) {
            if (meta.low_quality) copy->low_quality_files[file] = true;
        }
    }
    for (FileID file : in_renamed_folder) {
        rename_folder_scope(copy->symbols, file,
                            file_resolution_meta_[file].dir_base);
    }
    if (staging_) {
        staging_ = std::move(copy);
    } else {
        snapshot_.store(std::move(copy), std::memory_order_release);
    }
    return same_bindings;
}

void ReferenceTracker::apply_enrichment(
    std::span<const EnhancedSymbol> enriched) {
    if (enriched.empty()) return;
    write_snapshot([&](Snapshot& s) {
        for (const auto& es : enriched) {
            if (es.receiver_type.empty()) {
                EnhancedSymbol copy = es;
                copy.receiver_type = derive_receiver_type(es);
                s.symbols.set(copy.id, copy);
            } else {
                s.symbols.set(es.id, es);
            }
        }
    });
}

void ReferenceTracker::process_file_imports(
    FileID file_id, std::string_view file_path, std::string_view content) {
    queue_file_imports(
        import_resolver_.extract_file_imports(file_id, file_path, content));
}

void ReferenceTracker::queue_file_imports(FileImportData data) {
    if (!data.bindings.empty()) {
        import_data_.push_back(std::move(data));
    }
}

namespace {

/// Collects which references belong to which symbol, in the order they are
/// added. Symbol ids are given out in sequence, so an array counts them, from
/// the first id still in use to the last.
class RefsBySymbol {
  public:
    RefsBySymbol(SymbolID first, SymbolID end)
        : first_(first), starts_(end - first + 1) {}

    void add(SymbolID symbol, uint64_t ref) {
        if (!in_range(symbol)) return;  // No symbol of the index.
        const uint64_t at = symbol - first_;
        added_.emplace_back(at, ref);
        ++starts_[at + 1];
    }

    /// Makes `lists` say this. Only what differs is written, so the rest
    /// stays shared with the generation before.
    void write_changes(CowMap<SymbolID, std::vector<uint64_t>>& lists) && {
        std::vector<SymbolID> gone;
        for (const auto& [symbol, refs] : lists) {
            if (!in_range(symbol) || starts_[symbol - first_ + 1] == 0) {
                gone.push_back(symbol);
            }
        }
        for (SymbolID symbol : gone) lists.erase(symbol);

        std::partial_sum(starts_.begin(), starts_.end(), starts_.begin());
        std::vector<uint32_t> next(starts_.begin(), starts_.end() - 1);
        std::vector<uint64_t> refs(added_.size());
        for (const auto& [at, ref] : added_) refs[next[at]++] = ref;

        const std::span<const uint64_t> all(refs);
        for (size_t at = 0; at + 1 < starts_.size(); ++at) {
            const auto now =
                all.subspan(starts_[at], starts_[at + 1] - starts_[at]);
            if (now.empty()) continue;
            const SymbolID symbol = first_ + at;
            const auto held = lists.find(symbol);
            if (held == lists.end() ||
                !std::equal(now.begin(), now.end(), held->second.begin(),
                            held->second.end())) {
                lists[symbol].assign(now.begin(), now.end());
            }
        }
    }

  private:
    bool in_range(SymbolID symbol) const {
        return symbol >= first_ && symbol - first_ < starts_.size() - 1;
    }

    SymbolID first_;
    std::vector<uint32_t> starts_;  // counts, one place late, until summed
    std::vector<std::pair<uint64_t, uint64_t>> added_;
};

}  // namespace

void ReferenceTracker::rebind_all_references() { bind_references(true); }

void ReferenceTracker::process_all_references() { bind_references(false); }

void ReferenceTracker::bind_references(bool anew) {
    // Which path owns the clear (IDX-1). Inside a bulk window the queued
    // import data is the whole corpus (build_import_graph clears + rebuilds).
    // Outside one — the watch path / update_file reparse queues exactly the
    // saved file — only that file's bindings may change; a corpus clear here
    // used to wipe every other file's import bindings after one save.
    if (bulk_indexing.load(std::memory_order_acquire) != 0) {
        import_resolver_.build_import_graph(import_data_);
    } else {
        for (const auto& d : import_data_) {
            import_resolver_.replace_file_imports(d);
        }
    }
    import_data_.clear();
    collect_field_types();

    write_snapshot([&](Snapshot& s) {
        ExtendsByType extends;

        // The symbols of each file, for resolution. Nothing writes one while
        // the references are bound.
        absl::flat_hash_map<FileID, std::vector<const EnhancedSymbol*>>
            symbols_by_file;
        absl::flat_hash_map<std::string_view, std::vector<SymbolID>> prototypes;
        SymbolID first_symbol = next_symbol_id_;
        s.symbols.range([&](SymbolID id, const EnhancedSymbol& es) {
            symbols_by_file[es.symbol.file_id].push_back(&es);
            // An abstract one too: C++ `= 0` is all that a call can reach.
            if (es.symbol.declaration_only) {
                prototypes[es.symbol.name].push_back(id);
            }
            first_symbol = std::min(first_symbol, id);
            return true;
        });
        // A file that was removed leaves the symbols in another order.
        for (auto& [name, ids] : prototypes) std::sort(ids.begin(), ids.end());
        RefsBySymbol incoming(first_symbol, next_symbol_id_);
        RefsBySymbol outgoing(first_symbol, next_symbol_id_);

        // refs_by_file is a flat_hash_map, whose iteration order is randomized
        // per process. That order is user-visible (structure `used_by`,
        // relationships, imports), so walk the owning files in sorted id order;
        // within a file the slots are already in deterministic order.
        std::vector<FileID> ordered_ref_files;
        ordered_ref_files.reserve(s.refs_by_file.size());
        for (const auto& [owner_fid, ref_vec] : s.refs_by_file) {
            ordered_ref_files.push_back(owner_fid);
        }
        std::sort(ordered_ref_files.begin(), ordered_ref_files.end());

        for (FileID owner_fid : ordered_ref_files) {
          const std::vector<StoredRef>* ref_vec =
              &s.refs_by_file.find(owner_fid)->second;
          std::span<const EnhancedSymbol* const> file_syms;
          if (const auto it = symbols_by_file.find(owner_fid);
              it != symbols_by_file.end()) {
              file_syms = it->second;
          }
          for (uint32_t idx = 0; idx < ref_vec->size(); ++idx) {
            StoredRef ref = (*ref_vec)[idx];
            if (ref.dead) continue;
            const uint64_t ref_id = make_global_ref_id(owner_fid, idx + 1);
            const std::string_view name =
                ref.name_id < s.ref_names.size()
                    ? std::string_view(s.ref_names[ref.name_id])
                    : std::string_view{};
            if (anew) ref.source_symbol = ref.target_symbol = 0;
            SymbolID source_id = ref.source_symbol;
            SymbolID target_id = ref.target_symbol;
            // A file that came since may have the body.
            if (target_id != 0 && !prototypes.empty()) {
                const auto* target = s.symbols.get(target_id);
                if (target != nullptr && target->symbol.is_prototype())
                    target_id = 0;
            }

            if (source_id == 0) {
                source_id = find_symbol_at_location(s, owner_fid, ref.line,
                                                     ref.column);
                if (ref.type == ReferenceType::Extends) {
                    source_id = extending_type(s, source_id);
                }
                ref.source_symbol = source_id;
            }
            if (target_id == 0) {
                target_id = resolve_reference_target(s, ref, owner_fid, name,
                                                     file_syms, extends);
                // Few names have a prototype, and most references that found
                // nothing have another name.
                if (target_id == 0 && !prototypes.empty()) {
                    const auto declared =
                        prototypes.find(name.substr(name.rfind('.') + 1));
                    if (declared != prototypes.end()) {
                        target_id = resolve_to_prototype(s, ref, owner_fid, name,
                                                         declared->second);
                    }
                }
                ref.target_symbol = target_id;
            }
            // Most are resolved already, and a file whose references all are
            // stays shared with the generation before.
            if (source_id != (*ref_vec)[idx].source_symbol ||
                target_id != (*ref_vec)[idx].target_symbol) {
                std::vector<StoredRef>* own =
                    s.refs_by_file.find_mutable(owner_fid);
                (*own)[idx] = ref;
                ref_vec = own;
            }

            if (source_id != 0) {
                outgoing.add(source_id, ref_id);
                if (ref.type == ReferenceType::Extends) {
                    extends[source_id].push_back(ref.name_id);
                }
            }
            if (target_id != 0) {
                incoming.add(target_id, ref_id);
            }
          }
        }

        std::move(incoming).write_changes(s.incoming_refs);
        std::move(outgoing).write_changes(s.outgoing_refs);
        update_reference_stats(s);
    });

    // Both memos are intra-pass: resolve_reference_target (the sole
    // reference_cache_ user) only runs inside this function, and the
    // scope-chain memo's reuse window is the bulk enrichment that just
    // ended. Dropping them here reclaims the memory (the scope memo holds
    // FULL ScopeInfo vector copies) and closes a staleness hazard --
    // reference_cache_ had no per-entry validity guard, so a cached
    // SymbolID could outlive its symbol across passes. Each pass now
    // starts from truth and rebuilds its own memo.
    {
        std::lock_guard<std::mutex> lk(write_mu_);
        reference_cache_.clear();
        scope_chain_cache_.clear();
    }
}

void ReferenceTracker::remove_file(FileID file_id) {
    file_resolution_meta_.erase(file_id);
    if (field_types_by_file_.erase(file_id) != 0) field_types_ = nullptr;
    write_snapshot([&](Snapshot& s) {
        auto file_syms = s.symbols.get_symbols_by_file(file_id);
        std::vector<SymbolID> ids(file_syms.begin(), file_syms.end());

        for (SymbolID sym_id : ids) {
            // Remove outgoing references.
            if (auto it = s.outgoing_refs.find(sym_id);
                it != s.outgoing_refs.end()) {
                for (uint64_t ref_id : it->second) {
                    if (StoredRef* r = find_mutable_ref(s, ref_id)) {
                        if (r->target_symbol != 0) {
                            remove_from_incoming_refs(s, r->target_symbol,
                                                      ref_id);
                        }
                        r->dead = true;
                    }
                }
                s.outgoing_refs.erase(sym_id);
            }

            // Remove incoming references.
            if (auto it = s.incoming_refs.find(sym_id);
                it != s.incoming_refs.end()) {
                for (uint64_t ref_id : it->second) {
                    if (StoredRef* r = find_mutable_ref(s, ref_id)) {
                        if (r->source_symbol != 0) {
                            remove_from_outgoing_refs(s, r->source_symbol,
                                                      ref_id);
                        }
                        // Unresolve, don't just unlink: refs in OTHER files
                        // keep their slot (only this file's own refs die
                        // wholesale below), and a stale target_symbol would
                        // both dangle past the removal and suppress
                        // re-resolution — process_all_references only binds
                        // refs whose target_symbol is 0. Zeroing makes the
                        // watch path's remove→re-add cycle re-bind the edge.
                        r->target_symbol = 0;
                    }
                }
                s.incoming_refs.erase(sym_id);
            }

            s.symbols.remove(sym_id);
        }

        // A reference outside any symbol (a top-level call) is in no outgoing
        // list, so the walk above has not taken it off its target's.
        if (auto it = s.refs_by_file.find(file_id);
            it != s.refs_by_file.end()) {
            for (uint32_t i = 0; i < it->second.size(); ++i) {
                const StoredRef& r = it->second[i];
                if (r.dead || r.source_symbol != 0 || r.target_symbol == 0)
                    continue;
                remove_from_incoming_refs(s, r.target_symbol,
                                          make_global_ref_id(file_id, i + 1));
            }
        }

        // The file's own reference storage goes wholesale -- this is the
        // payoff of the per-file store: no per-reference hash erases, and
        // any tombstones the symbol walk above left in it die with it.
        s.refs_by_file.erase(file_id);
        s.scopes_by_file.erase(file_id);
        s.low_quality_files.erase(file_id);

        // Recompute, don't decrement. update_reference_stats derives every
        // count from the surviving incoming/outgoing maps and refs_by_file,
        // so it is exact (no blind decrement can go negative or miss an
        // edge) and idempotent (a second remove of an already-gone file
        // re-derives the same numbers). Without this, remove_file erased the
        // edge maps but left the per-symbol counts and the global stats set
        // at their pre-removal values, so callers counts and sort=refs
        // (incoming_ref_count) and index_stats went stale after any watch
        // delete or update_file (MCP-3).
        if (counts_wait_) {
            counts_due_ = true;
        } else {
            update_reference_stats(s);
        }
    });

    import_resolver_.remove_file(file_id);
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

// -- Internal helpers --------------------------------------------------------

void ReferenceTracker::remove_from_incoming_refs(Snapshot& s,
                                                  SymbolID symbol_id,
                                                  uint64_t ref_id) {
    std::vector<uint64_t>* refs = s.incoming_refs.find_mutable(symbol_id);
    if (refs == nullptr) return;
    std::erase(*refs, ref_id);
    if (refs->empty()) s.incoming_refs.erase(symbol_id);
}

void ReferenceTracker::remove_from_outgoing_refs(Snapshot& s,
                                                  SymbolID symbol_id,
                                                  uint64_t ref_id) {
    std::vector<uint64_t>* refs = s.outgoing_refs.find_mutable(symbol_id);
    if (refs == nullptr) return;
    std::erase(*refs, ref_id);
    if (refs->empty()) s.outgoing_refs.erase(symbol_id);
}

uint64_t ReferenceTracker::make_global_ref_id(FileID file_id,
                                               uint32_t local_ref_id) {
    return (static_cast<uint64_t>(file_id) << 32) |
           static_cast<uint64_t>(local_ref_id);
}

bool ReferenceTracker::compute_is_exported(std::string_view path,
                                            std::string_view symbol_name) {
    if (symbol_name.empty()) return false;

    // Visibility rule is keyed by language family from the centralized table
    // (language_map.h) rather than a private extension list.
    switch (language_info_for_path(path).family) {
        case LangFamily::kGo:
            return std::isupper(static_cast<unsigned char>(symbol_name[0])) != 0;
        case LangFamily::kPython:
        case LangFamily::kRuby:
            return !symbol_name.starts_with('_');
        case LangFamily::kJsTs:
            return !symbol_name.starts_with('_') && !symbol_name.starts_with('#');
        default:
            // C/C++, Java, Kotlin, Rust, C#, PHP, Zig, and unknown: assume
            // exported.
            return true;
    }
}

uint32_t ReferenceTracker::intern_ref_name(Snapshot& s,
                                           std::string_view name) {
    if (const auto it = ref_name_ids_.find(name); it != ref_name_ids_.end()) {
        return it->second;
    }
    const auto id = static_cast<uint32_t>(s.ref_names.size());
    s.ref_names.emplace_back(name);
    ref_name_ids_[name] = id;
    return id;
}

ScopeChain ReferenceTracker::build_symbol_scope_chain(
    const Symbol& symbol, std::span<const ScopeInfo> scopes) {

    // Select the enclosing scopes first; the hash-cons key is the CONTENT
    // of this selection. Keying on the symbol's own line span (the first
    // cut) made sharing impossible for siblings on different lines --
    // measured 19% dedup at next.js scale where class members should
    // share almost fully.
    thread_local std::vector<const ScopeInfo*> selected;
    selected.clear();
    for (const auto& scope : scopes) {
        if (scope.start_line <= symbol.line &&
            (scope.end_line == 0 || scope.end_line >= symbol.line)) {
            selected.push_back(&scope);
        }
    }

    uint64_t h = kFnvOffset64;
    for (const ScopeInfo* sc : selected) {
        h ^= static_cast<uint64_t>(sc->start_line);
        h *= kFnvPrime64;
        h ^= static_cast<uint64_t>(sc->end_line);
        h *= kFnvPrime64;
        for (char c : sc->name) {
            h ^= static_cast<uint64_t>(static_cast<uint8_t>(c));
            h *= kFnvPrime64;
        }
    }

    auto matches = [&](const ScopeChain& chain) {
        if (chain.size() != selected.size()) return false;
        for (size_t i = 0; i < selected.size(); ++i) {
            const ScopeInfo& a = chain[i];
            const ScopeInfo* b = selected[i];
            if (a.start_line != b->start_line || a.end_line != b->end_line ||
                a.name != b->name || a.full_path != b->full_path) {
                return false;
            }
        }
        return true;
    };

    if (auto it = scope_chain_cache_.find(h);
        it != scope_chain_cache_.end() && matches(it->second.scope_chain)) {
        return it->second.scope_chain;
    }

    auto chain = std::make_shared<std::vector<ScopeInfo>>();
    chain->reserve(selected.size());
    for (const ScopeInfo* sc : selected) chain->push_back(*sc);

    ScopeChain shared{std::move(chain)};
    scope_chain_cache_[h] = ScopeChainCacheEntry{.scope_chain = shared};
    return shared;
}


SymbolID ReferenceTracker::find_symbol_at_location(
    const Snapshot& s, FileID file_id, int line, int col) const {

    if (symbol_location_index_ != nullptr) {
        return symbol_location_index_->find_symbol_id_at_position(
            file_id, line, col);
    }

    // Fallback: linear scan.
    auto file_syms = s.symbols.get_symbols_by_file(file_id);
    for (SymbolID id : file_syms) {
        if (const auto* sym = s.symbols.get(id)) {
            if (sym->symbol.is_local) continue;
            if (sym->symbol.line <= line && sym->symbol.end_line >= line) {
                if (sym->symbol.line == line) {
                    if (col >= sym->symbol.column &&
                        col <= sym->symbol.end_column) {
                        return id;
                    }
                } else if (sym->symbol.line < line &&
                           sym->symbol.end_line > line) {
                    return id;
                }
            }
        }
    }
    return 0;
}

namespace {

/// Symbols a TYPE-position reference may resolve to.
bool is_type_like_symbol(SymbolType t) {
    switch (t) {
        case SymbolType::Class:
        case SymbolType::Struct:
        case SymbolType::Interface:
        case SymbolType::Type:
        case SymbolType::Enum:
        case SymbolType::Record:
        case SymbolType::Delegate:
            return true;
        default:
            return false;
    }
}

}  // namespace

SymbolID ReferenceTracker::extending_type(const Snapshot& s,
                                          SymbolID at_location) {
    const auto* field = s.symbols.get(at_location);
    if (field == nullptr || field->symbol.type != SymbolType::Field) {
        return at_location;
    }
    SymbolID innermost = at_location;
    int innermost_line = 0;
    for (SymbolID id : s.symbols.get_symbols_by_file(field->symbol.file_id)) {
        const auto* sym = s.symbols.get(id);
        if (sym != nullptr && is_type_like_symbol(sym->symbol.type) &&
            sym->symbol.line > innermost_line &&
            sym->symbol.line <= field->symbol.line &&
            sym->symbol.end_line >= field->symbol.end_line) {
            innermost = id;
            innermost_line = sym->symbol.line;
        }
    }
    return innermost;
}

uint64_t ReferenceTracker::fnv1a_hash_name(std::string_view name) {
    uint64_t h = kFnvOffset64;
    for (char c : name) {
        h ^= static_cast<uint64_t>(static_cast<uint8_t>(c));
        h *= kFnvPrime64;
    }
    return h;
}

namespace {
// Bare type name from a possibly-decorated receiver token: "*chi.Mux" -> "Mux".
std::string_view bare_type_name(std::string_view t) {
    size_t i = 0;
    while (i < t.size() && (t[i] == '*' || t[i] == '&')) ++i;
    t = t.substr(i);
    if (auto dot = t.rfind('.'); dot != std::string_view::npos)
        t = t.substr(dot + 1);
    return t;
}

// Go method-receiver type from a signature: "func (r *Mux) M(...)" -> "Mux".
std::string_view go_signature_receiver(std::string_view sig) {
    constexpr std::string_view kFunc = "func (";
    if (sig.rfind(kFunc, 0) != 0) return {};
    auto close = sig.find(')', kFunc.size());
    if (close == std::string_view::npos) return {};
    std::string_view recv = sig.substr(kFunc.size(), close - kFunc.size());
    if (auto sp = recv.rfind(' '); sp != std::string_view::npos)
        recv = recv.substr(sp + 1);  // drop the receiver var name
    return bare_type_name(recv);
}

/// The receiver_type WRITER the field never had: the /list-symbols
/// receiver filter compares against EnhancedSymbol::receiver_type, and
/// with no writer it silently matched nothing. Derivation mirrors the
/// matcher (symbol_matches_receiver_type): Go methods from the signature
/// receiver, class-language methods from the NEAREST enclosing
/// Class/Struct scope (chains are ordered outermost-first, so scan from
/// the back). Top-level symbols stay "" -- absence keeps its meaning.
std::string derive_receiver_type(const EnhancedSymbol& es) {
    // Receiver semantics are METHOD-ONLY: the receiver filter answers "which
    // methods hang off type T". The type symbol itself, its fields, nested
    // types etc. carry no receiver — deriving one for them made
    // `symbols --receiver T` list the class and every field instead of its
    // methods (filter contract: server_endpoints_symbols.cpp /
    // handlers_explore.cpp receiver filters).
    const SymbolType st = es.symbol.type;
    if (st != SymbolType::Function && st != SymbolType::Method) return {};
    if (auto recv = go_signature_receiver(es.signature); !recv.empty()) {
        return std::string(recv);
    }
    // Out-of-class C++ definition: `Class::method` / `Outer::Inner::method`
    // carries its receiver in the qualified NAME (the scope chain holds no
    // Class scope for a definition at namespace/file scope). The
    // penultimate qualifier is the receiver type. Heuristic limit: a
    // namespace-qualified free function (`ns::fn` written qualified at
    // definition) is indistinguishable here and reads its qualifier as a
    // receiver.
    const std::string& nm = es.symbol.name;
    if (auto pos = nm.rfind("::"); pos != std::string::npos && pos > 0) {
        std::string_view qual(nm.data(), pos);
        if (auto prev = qual.rfind("::"); prev != std::string_view::npos) {
            qual = qual.substr(prev + 2);
        }
        if (!qual.empty()) return std::string(bare_type_name(qual));
    }
    // `friend void f();` declares a function outside of the class around it.
    if (st == SymbolType::Function && es.symbol.is_prototype()) return {};
    if (es.symbol.in_object_literal) return {};
    const auto& chain = es.scope_chain;
    for (size_t i = chain.size(); i > 0; --i) {
        const ScopeInfo& sc = chain[i - 1];
        if (sc.type == ScopeType::Class || sc.type == ScopeType::Struct) {
            return std::string(bare_type_name(sc.name));
        }
    }
    return {};
}

// Does this symbol's owning/receiver type equal `recv_type`? Matches Go
// receivers (parsed from the signature) and class-based languages (the
// enclosing class appears in scope_chain).
bool symbol_matches_receiver_type(const EnhancedSymbol& sym,
                                  std::string_view recv_type) {
    if (go_signature_receiver(sym.signature) == recv_type) return true;
    if (sym.symbol.in_object_literal) return false;
    for (const auto& sc : sym.scope_chain) {
        // The chain holds every enclosing scope, the symbol's own included:
        // a METHOD named List is no evidence that its owner is a type List.
        if (sc.type == ScopeType::Function || sc.type == ScopeType::Method ||
            sc.type == ScopeType::Variable || sc.type == ScopeType::Block)
            continue;
        if (bare_type_name(sc.name) == recv_type) return true;
    }
    return false;
}

// Whether only a receiver leads to a symbol of this type.
bool is_member(SymbolType type) {
    return type == SymbolType::Method || type == SymbolType::Field ||
           type == SymbolType::Property;
}

// See LangFamily in the header for why families rather than exact languages.
// Delegates to the centralized extension table (language_map.h): the single
// source of truth for extension -> family, shared with every other site.
ReferenceTracker::LangFamily language_family_for_path(std::string_view path) {
    return language_info_for_path(path).family;
}

// A file that does not activate the Refs capability loses to library code
// when an ambiguous name has to be resolved without import evidence — tests,
// benchmarks, examples, vendored trees, generated emitters. The attribute
// registry is the single authority; this used to hold a private list
// ("benchmarks", "fixtures") on top of a builtin-only classifier, so a
// project's own `.lci.kdl` attributes never reached reference resolution.
// Runs once per file at process_file time, never on a read path.
bool is_low_quality_path(const PathAttrRegistry& registry,
                         std::string_view path) {
    PathClassifier classifier(registry);
    return !registry.activates(classifier.classify(path), Capability::Refs);
}

// Directory identity for package-proximity resolution (Go package = dir; most
// languages cluster a module per directory). Hash of the parent-directory
// prefix; files in the repo root share the empty-dir hash.
uint64_t dir_hash_of_path(std::string_view path) {
    auto slash = path.rfind('/');
    std::string_view dir =
        (slash == std::string_view::npos) ? std::string_view{}
                                          : path.substr(0, slash);
    uint64_t h = kFnvOffset64;
    for (char c : dir) {
        h ^= static_cast<unsigned char>(c);
        h *= kFnvPrime64;
    }
    return h;
}

std::string dir_base_of_path(std::string_view path) {
    auto sl = path.find_last_of("/\\");
    if (sl == std::string_view::npos) return {};
    auto dir = path.substr(0, sl);
    auto sl2 = dir.find_last_of("/\\");
    return std::string(sl2 == std::string_view::npos ? dir
                                                     : dir.substr(sl2 + 1));
}

std::string file_stem_of_path(std::string_view path) {
    if (auto sl = path.find_last_of("/\\"); sl != std::string_view::npos)
        path = path.substr(sl + 1);
    if (auto dot = path.rfind('.'); dot != std::string_view::npos)
        path = path.substr(0, dot);
    return std::string(path);
}
}  // namespace

std::pair<std::string_view, std::string_view>
ReferenceTracker::receiver_and_name(std::string_view full_name) const {
    const auto dot = full_name.rfind('.');
    if (dot == std::string_view::npos) return {{}, full_name};
    std::string_view receiver = full_name.substr(0, dot);
    // Field-access chain: the receiver is itself "Owner.field" (the
    // extractor emits "RequestEvent.App.Method" for e.App.Method() where
    // e is typed RequestEvent). Resolve the field's type from the
    // cross-file field table and continue as if the receiver were that
    // type — one level of field access.
    if (auto fdot = receiver.rfind('.'); fdot != std::string_view::npos) {
        if (auto oit = field_types_->find(std::string(receiver.substr(0, fdot)));
            oit != field_types_->end()) {
            if (auto fit =
                    oit->second.find(std::string(receiver.substr(fdot + 1)));
                fit != oit->second.end()) {
                receiver = fit->second;
            }
        }
    }
    return {receiver, full_name.substr(dot + 1)};
}

namespace {
/// Takes the last name off `Outer<A::B>::Type` and gives it without its
/// template arguments: `Type`, then `Outer`.
std::string_view take_last_scope(std::string_view& qualifier) {
    size_t start = qualifier.size();
    for (int depth = 0; start > 0; --start) {
        const char c = qualifier[start - 1];
        if (c == '>') ++depth;
        if (c == '<') --depth;
        if (c == ':' && depth == 0) break;
    }
    const std::string_view name = qualifier.substr(start);
    qualifier = qualifier.substr(0, start < 2 ? 0 : start - 2);
    return name.substr(0, name.find('<'));
}

/// Whether a definition under this qualifier, `space::Outer::Type`, can be the
/// one of `prototype`.
bool names_the_scope(const SymbolStore& symbols, std::string_view qualifier,
                     const EnhancedSymbol& prototype) {
    const ScopeChain& scopes = prototype.scope_chain;
    // The class around a `friend` is no part of the function's name.
    const bool member = prototype.symbol.type != SymbolType::Function;
    for (size_t i = member ? scopes.size() : 0; i > 0; --i) {
        const ScopeInfo& scope = scopes[i - 1];
        if (scope.type != ScopeType::Class && scope.type != ScopeType::Struct)
            continue;
        if (take_last_scope(qualifier) != scope.name) return false;
    }
    // A C++ namespace is no scope of the chain, but it is a symbol.
    while (!qualifier.empty()) {
        const auto spaces =
            symbols.get_symbols_by_name(take_last_scope(qualifier));
        if (std::none_of(spaces.begin(), spaces.end(), [&](SymbolID id) {
                const auto* space = symbols.get(id);
                return space != nullptr &&
                       space->symbol.type == SymbolType::Namespace &&
                       space->symbol.file_id == prototype.symbol.file_id &&
                       space->symbol.line <= prototype.symbol.line &&
                       space->symbol.end_line >= prototype.symbol.end_line;
            }))
            return false;
    }
    return true;
}
}  // namespace

SymbolID ReferenceTracker::Snapshot::body_of_prototype(
    const EnhancedSymbol& prototype, FileID caller) const {
    // `Type::name` or `space::name`, out of line. A body under the bare name
    // is for resolve_reference_target to find.
    const EnhancedSymbol* body = nullptr;
    for (SymbolID id :
         symbols.get_members_by_last_name(prototype.symbol.name)) {
        const auto* sym = symbols.get(id);
        if (sym == nullptr || sym->symbol.declaration_only ||
            sym->parameter_count != prototype.parameter_count ||
            !can_reach_file(caller, sym->symbol.file_id))
            continue;
        const std::string_view full = sym->symbol.name;
        if (!names_the_scope(
                symbols,
                full.substr(0, full.size() - prototype.symbol.name.size() - 2),
                prototype))
            continue;
        // Two types of that name: the prototype is what is known.
        if (body != nullptr && body->symbol.file_id != sym->symbol.file_id)
            return prototype.id;
        if (body == nullptr) body = sym;
    }
    return body != nullptr ? body->id : prototype.id;
}

SymbolID ReferenceTracker::resolve_to_prototype(
    const Snapshot& s, const StoredRef& ref, FileID owner_fid,
    std::string_view full_name, std::span<const SymbolID> declared) const {
    const auto split = receiver_and_name(full_name);
    const std::string_view receiver = split.first;
    const std::string_view name = split.second;
    if (ref.type_position || ref.type == ReferenceType::Extends ||
        ref.type == ReferenceType::Implements)
        return 0;
    // The type of the receiver is not known, so any type could be meant.
    if (ref.foreign_receiver && receiver.empty()) return 0;
    const auto owner = file_resolution_meta_.find(owner_fid);
    if (owner == file_resolution_meta_.end()) return 0;
    const FileResolutionMeta& here = owner->second;
    if (here.language_family != LangFamily::kCFamily &&
        here.language_family != LangFamily::kJsTs)
        return 0;
    const auto eligible = [&](const EnhancedSymbol* sym) {
        if (sym == nullptr) return false;
        const auto meta = file_resolution_meta_.find(sym->symbol.file_id);
        return meta != file_resolution_meta_.end() &&
               meta->second.language_family == here.language_family &&
               s.can_reach_file(owner_fid, sym->symbol.file_id);
    };

    // The type whose member can be meant. Without a receiver it is the one of
    // the method that calls: C++ needs no `this->` for its own members.
    std::string_view type = bare_type_name(receiver);
    if (receiver.empty() && !ref.never_member &&
        here.language_family == LangFamily::kCFamily) {
        if (const auto* source = s.symbols.get(ref.source_symbol))
            type = source->receiver_type;
    }
    type = type.substr(0, type.find('<'));
    using Found = absl::InlinedVector<const EnhancedSymbol*, 4>;
    Found members, functions;
    for (SymbolID id : declared) {
        const auto* sym = s.symbols.get(id);
        if (sym == nullptr) continue;
        const bool member = !type.empty() && sym->receiver_type == type;
        const bool function =
            receiver.empty() && sym->symbol.type == SymbolType::Function;
        if ((!member && !function) || !eligible(sym)) continue;
        // Outside of `List`, the name `Iterator` is not `List::Iterator`.
        if (!receiver.empty() &&
            std::count_if(sym->scope_chain.begin(), sym->scope_chain.end(),
                          [](const ScopeInfo& scope) {
                              return scope.type == ScopeType::Class ||
                                     scope.type == ScopeType::Struct;
                          }) != 1)
            continue;
        (member ? members : functions).push_back(sym);
    }
    if (members.empty()) {
        if (functions.empty()) return 0;
        if (ref.never_member &&
            import_resolver_.is_from_runtime(owner_fid, name))
            return 0;
        // Several bodies are as good as each other: that stays unresolved.
        for (SymbolID id : s.symbols.get_symbols_by_name(name)) {
            const auto* sym = s.symbols.get(id);
            if (eligible(sym) && !sym->symbol.is_local &&
                !sym->symbol.declaration_only &&
                sym->symbol.type != SymbolType::Method &&
                is_callable_definition(sym->symbol.type))
                return 0;
        }
    }
    Found& found = members.empty() ? functions : members;

    const auto prefer = [&found](const auto& better) {
        if (std::any_of(found.begin(), found.end(), better)) {
            found.erase(
                std::remove_if(found.begin(), found.end(), std::not_fn(better)),
                found.end());
        }
    };
    prefer([&](const EnhancedSymbol* sym) {
        return sym->symbol.file_id == owner_fid;
    });
    prefer([&](const EnhancedSymbol* sym) {
        return sym->parameter_count == ref.stored_arg_count();
    });
    // A function may be declared in many files, but it has one body.
    SymbolID target = 0;
    for (const auto* sym : found) {
        const SymbolID body = s.body_of_prototype(*sym, owner_fid);
        if (target == 0) {
            target = body;
        } else if (target != body &&
                   sym->symbol.file_id != found.front()->symbol.file_id) {
            return 0;
        }
    }
    return target;
}

SymbolID ReferenceTracker::resolve_reference_target(
    const Snapshot& s, const StoredRef& ref, FileID owner_fid,
    std::string_view full_name,
    std::span<const EnhancedSymbol* const> file_symbols,
    const ExtendsByType& extends) {

    if (full_name.empty()) return 0;

    // (file_id, FULL 64-bit name hash). Truncating the hash to 32 bits (the
    // former key) collided two names in one file at birthday odds, and the
    // loser silently resolved to the winner's symbol.
    // Foreign-receiver calls resolve under extra gates that depend on the
    // SOURCE symbol (never-self, no-guess), so they get their own cache slot
    // keyed by the source as well — sharing the bare-name entry would leak
    // one caller's exclusion to every other call site of the name.
    uint64_t name_hash = fnv1a_hash_name(full_name);
    LangFamily owner_language = LangFamily::kUnknown;
    if (auto mit = file_resolution_meta_.find(owner_fid);
        mit != file_resolution_meta_.end()) {
        owner_language = mit->second.language_family;
    }
    const bool rust_owner = owner_language == LangFamily::kRust;
    // In these languages a declaration without a body says that the body is
    // elsewhere: resolve_to_prototype takes it when the index has no body. A
    // Go interface or a Rust trait is itself what a call reaches.
    const bool bodies_only = owner_language == LangFamily::kCFamily ||
                             owner_language == LangFamily::kJsTs;
    const auto passed_over = [bodies_only](const EnhancedSymbol& sym) {
        return bodies_only && sym.symbol.declaration_only;
    };
    if (ref.foreign_receiver || rust_owner) {
        // Rust bare-call resolution is source-dependent (a method's bare
        // self-name call is the shadowing free function), so Rust refs get
        // per-source cache slots too.
        name_hash ^= 0x9e3779b97f4a7c15ULL *
                     (static_cast<uint64_t>(ref.source_symbol) | 1ULL);
    }
    // Type-position refs resolve against a different candidate set, so they
    // must not share cache entries with same-named value/call refs.
    if (ref.type_position) name_hash ^= 0xd6e8feb86659fd93ULL;
    // Neither do calls: they never resolve to a member of an enum.
    if (ref.type == ReferenceType::Call) name_hash ^= 0xe7037ed1a0b428dbULL;
    // Arity-preferring resolution: a known call-site argument count changes
    // the answer among same-name overloads, so it gets its own cache slot.
    const uint8_t call_args = ref.stored_arg_count();
    if (ref.never_member) name_hash ^= 0x8ebc6af09c88c6e3ULL;
    if (call_args != 255) {
        name_hash ^= 0xa0761d6478bd642fULL * (static_cast<uint64_t>(call_args) + 1);
    }
    std::pair<FileID, uint64_t> cache_key{owner_fid, name_hash};

    if (auto it = reference_cache_.find(cache_key);
        it != reference_cache_.end()) {
        return it->second;
    }

    // Scope-typed method ref "Type.M" (emitted by the extractor when the
    // receiver's type is locally known): resolve to the method named M whose
    // receiver/owning type is Type — the precise target among same-named
    // methods. Bare lookup name is M; on no receiver-type match we fall through
    // to the name-based path on M (so unknown/dynamic receivers degrade to the
    // existing behavior rather than failing).
    const auto split = receiver_and_name(full_name);
    const std::string_view recv_type = split.first;
    const std::string_view name = split.second;
    bool typed_receiver_miss = false;
    if (!recv_type.empty()) {
        if (!name.empty()) {
            // Among the type's same-named methods (overloads), a known
            // call-site argument count picks the exact-arity sibling;
            // without one — or with no exact match (default/variadic
            // parameters) — the first receiver-type match stands. Arity
            // PREFERS, never drops (okhttp: create(x) inside create(x, y)
            // collapsed into false recursion).
            // Zig: a qualified receiver may name the defining FILE
            // (`const m = @import("x.zig"); m.f()` emits "x.f") — the
            // import IS the evidence, so a stem match counts like a
            // receiver-type match.
            bool zig_owner = false;
            if (auto zit = file_resolution_meta_.find(owner_fid);
                zit != file_resolution_meta_.end() &&
                zit->second.language_family == LangFamily::kZig) {
                zig_owner = true;
            }
            bool go_owner = false;
            if (auto fmit = file_resolution_meta_.find(owner_fid);
                fmit != file_resolution_meta_.end() &&
                fmit->second.language_family == LangFamily::kGo) {
                go_owner = true;
            }
            // A type is only a receiver for code of its own language family:
            // C# `new Desktop(...)` never builds a TypeScript interface of
            // that name (unknown families stay eligible, as below).
            LangFamily owner_family = LangFamily::kUnknown;
            if (auto omit = file_resolution_meta_.find(owner_fid);
                omit != file_resolution_meta_.end()) {
                owner_family = omit->second.language_family;
            }
            auto other_family = [&](const EnhancedSymbol& sym) {
                if (owner_family == LangFamily::kUnknown) return false;
                auto mit = file_resolution_meta_.find(sym.symbol.file_id);
                return mit != file_resolution_meta_.end() &&
                       mit->second.language_family != LangFamily::kUnknown &&
                       mit->second.language_family != owner_family;
            };
            auto stem_matches = [&](const EnhancedSymbol& sym,
                                    std::string_view rtype) {
                auto mit = file_resolution_meta_.find(sym.symbol.file_id);
                if (mit == file_resolution_meta_.end()) return false;
                // Zig: file IS the namespace. Go: package name is the
                // directory basename — pkg.Func resolves into that dir.
                if (zig_owner && mit->second.stem == rtype) return true;
                if (go_owner && mit->second.dir_base == rtype &&
                    mit->second.language_family == LangFamily::kGo)
                    return true;
                return false;
            };
            // Receiver-type frontier: the named type first, then types it
            // EMBEDS (Go promotion: `type PB struct { core.App }` puts App's
            // methods on PB) — followed via the struct's own Extends
            // references, bounded BFS. Embedding is declared in source, so
            // this is evidence, not a guess.
            absl::InlinedVector<std::string, 4> frontier;
            frontier.emplace_back(recv_type);
            absl::flat_hash_set<std::string> seen_types;
            seen_types.insert(std::string(recv_type));
            SymbolID typed_first = 0;
            for (size_t fi = 0; fi < frontier.size() && fi < 16; ++fi) {
                const std::string& rtype = frontier[fi];
                // Returns a nonzero id on an exact-arity hit (resolution is
                // done); otherwise records the first receiver match.
                auto typed_candidate = [&](SymbolID id,
                                           bool receiver_in_name) -> SymbolID {
                    const auto* sym = s.symbols.get(id);
                    if (sym == nullptr || other_family(*sym) ||
                        passed_over(*sym))
                        return 0;
                    if (!receiver_in_name &&
                        !symbol_matches_receiver_type(*sym, rtype) &&
                        !stem_matches(*sym, rtype))
                        return 0;
                    if (call_args != 255 &&
                        sym->parameter_count == call_args) {
                        return id;
                    }
                    if (typed_first == 0) typed_first = id;
                    return 0;
                };
                for (SymbolID id : s.symbols.get_symbols_by_name(name)) {
                    if (SymbolID hit = typed_candidate(id, false)) {
                        reference_cache_[cache_key] = hit;
                        return hit;
                    }
                }
                // C++ out-of-line member definitions are stored under their
                // QUALIFIED name (Type::method) and never appear in the
                // bare-name bucket; the qualified name itself carries the
                // receiver match.
                std::string qual_name;
                qual_name.reserve(rtype.size() + 2 + name.size());
                qual_name.append(rtype).append("::").append(name);
                for (SymbolID id : s.symbols.get_symbols_by_name(qual_name)) {
                    if (SymbolID hit = typed_candidate(id, true)) {
                        reference_cache_[cache_key] = hit;
                        return hit;
                    }
                }
                if (typed_first != 0) break;
                if (fi + 1 >= 3) continue;  // depth bound on expansion
                // Expand: what the type symbols named rtype extend.
                for (SymbolID tid : s.symbols.get_symbols_by_name(rtype)) {
                    const auto* tsym = s.symbols.get(tid);
                    if (tsym == nullptr || other_family(*tsym) ||
                        !is_type_like_symbol(tsym->symbol.type))
                        continue;
                    auto oit = extends.find(tid);
                    if (oit == extends.end()) continue;
                    for (uint32_t name_id : oit->second) {
                        if (name_id >= s.ref_names.size()) continue;
                        std::string ename = s.ref_names[name_id];
                        // Qualified embeds (core.App) name the bare type.
                        if (auto dot = ename.rfind('.');
                            dot != std::string::npos)
                            ename = ename.substr(dot + 1);
                        if (seen_types.insert(ename).second)
                            frontier.push_back(std::move(ename));
                    }
                }
            }
            if (typed_first != 0) {
                reference_cache_[cache_key] = typed_first;
                return typed_first;
            }
            // The receiver's type is KNOWN and no method of that type has
            // this name (a stdlib/extension call the index cannot see, or an
            // inherited method on a supertype). That evidence positively
            // excludes every same-named method on unrelated types, so the
            // name-only paths below (same-file fast path, unique-candidate /
            // same-dir fallback) are forbidden — they are what resolved every
            // Kotlin stdlib `.apply {}` to ConnectionSpec.apply (reach 1 ->
            // 155, okhttp audit) and zls initCapacity to reach=146. Import
            // evidence still resolves; a missing edge is the cheaper error.
            typed_receiver_miss = true;
        }
    }

    // `Reset()` is the function, not the `Reset` of an enum beside it.
    const auto is_uncallable = [&ref](SymbolType type) {
        return (ref.type == ReferenceType::Call &&
                type == SymbolType::EnumMember) ||
               (ref.never_member && is_member(type));
    };

    bool exclude_source = false;
    // Check same-file symbols first (fast path). A foreign-receiver call of
    // unknown type takes NO name-only match at all — not the calling symbol
    // (the `files.size()` false self-loop class) and not its same-file
    // neighbors either: every `.as_ref()` inside glob.rs resolving to
    // `Glob::as_ref` gave a 3-line trait impl reach=152 (ripgrep audit).
    // Such calls resolve only through receiver-type or import evidence.
    if (!ref.foreign_receiver && !typed_receiver_miss) {
        // Rust bare calls inside a METHOD can never be the method itself
        // (method calls require `self.`): `trim_line_terminator(...)` inside
        // StandardImpl::trim_line_terminator is the same-named FREE function,
        // and picking the method reported fake recursion (ripgrep audit).
        SymbolID first_match = 0, other_match = 0, exact_arity = 0;
        for (const EnhancedSymbol* sym : file_symbols) {
            if (sym->symbol.name != name) continue;
            if (ref.type_position && !is_type_like_symbol(sym->symbol.type))
                continue;
            if (is_uncallable(sym->symbol.type) || passed_over(*sym)) continue;
            if (first_match == 0) first_match = sym->id;
            if (sym->id != ref.source_symbol && other_match == 0)
                other_match = sym->id;
            if (call_args != 255 && exact_arity == 0 &&
                sym->parameter_count == call_args) {
                exact_arity = sym->id;
            }
        }
        // A known argument count picks the exact-arity overload; a bare call
        // matching a same-named sibling's arity but not the enclosing
        // function's is delegation, not recursion (okhttp audit: 6/8
        // recursion entries were this). No exact match keeps first_match —
        // default/variadic parameters make a smaller call legal.
        if (exact_arity != 0) first_match = exact_arity;
        bool rust_method_self_shadow = false;
        if (rust_owner && first_match == ref.source_symbol) {
            const auto* src = s.symbols.get(ref.source_symbol);
            if (src != nullptr && src->symbol.type == SymbolType::Method) {
                if (other_match != 0) {
                    reference_cache_[cache_key] = other_match;
                    return other_match;
                }
                // Only the method itself matches in this file; the real
                // callee (a same-named free function, often in another
                // crate) must come from cross-file resolution with the
                // method excluded.
                rust_method_self_shadow = true;
                first_match = 0;
            }
        }
        if (first_match != 0) {
            reference_cache_[cache_key] = first_match;
            return first_match;
        }
        if (rust_method_self_shadow) exclude_source = true;
    }

    if (ref.never_member && import_resolver_.is_from_runtime(owner_fid, name)) {
        reference_cache_[cache_key] = 0;
        return 0;
    }

    // Cross-file: gate candidates by language family first — a call in a
    // Python file must not resolve to a same-named symbol in a vendored C++
    // tree just because the name matches (unknown families stay eligible).
    auto candidates = s.symbols.get_symbols_by_name(name);
    SymbolID resolved = 0;
    if (!candidates.empty()) {
        LangFamily ref_family = LangFamily::kUnknown;
        bool ref_low_quality = false;
        uint64_t ref_dir_hash = 0;
        if (auto mit = file_resolution_meta_.find(owner_fid);
            mit != file_resolution_meta_.end()) {
            ref_family = mit->second.language_family;
            ref_low_quality = mit->second.low_quality;
            ref_dir_hash = mit->second.dir_hash;
        }
        // Inline capacity covers the overwhelmingly common 1-2 candidate
        // case; this runs per cache-miss on the index-build path, so a
        // throwaway heap allocation here is against the perf mandate.
        //
        // Eligibility gates (D2 — a wrong edge inflates reach for an
        // unrelated symbol, so ineligible candidates are dropped up front):
        //   - language family: a Python call never links into a vendored
        //     C++ tree (unknown families stay eligible);
        //   - quality: a PRODUCTION caller never links into test/example/
        //     vendored/generated code (guzzle's tests/bootstrap.php
        //     curl_setopt shim collected every production call). Low-quality
        //     callers keep all candidates — tests legitimately call helpers.
        absl::InlinedVector<SymbolID, 8> filtered;
        SymbolID same_dir = 0;
        int same_dir_count = 0;
        for (SymbolID id : candidates) {
            if ((ref.foreign_receiver || exclude_source) &&
                id == ref.source_symbol)
                continue;
            const auto* sym = s.symbols.get(id);
            if (sym == nullptr) continue;
            // Type positions never resolve to a function/variable: the
            // class-vs-constructor name tie is what turned every C++ type
            // use into an ambiguous no-edge.
            if (ref.type_position && !is_type_like_symbol(sym->symbol.type))
                continue;
            if (is_uncallable(sym->symbol.type) || passed_over(*sym)) continue;
            // C++ `find(...)` is not the parameter `find` of a function in
            // another file.
            if (sym->symbol.is_local && sym->symbol.file_id != owner_fid) {
                continue;
            }
            // `copy(a, b)` in another file is not the field `copy` of a type.
            if (ref.type == ReferenceType::Call &&
                sym->symbol.type == SymbolType::Field) {
                continue;
            }
            LangFamily family = LangFamily::kUnknown;
            bool low_quality = false;
            uint64_t dir_hash = 0;
            if (auto it2 = file_resolution_meta_.find(sym->symbol.file_id);
                it2 != file_resolution_meta_.end()) {
                family = it2->second.language_family;
                low_quality = it2->second.low_quality;
                dir_hash = it2->second.dir_hash;
            }
            if (ref_family != LangFamily::kUnknown &&
                family != LangFamily::kUnknown && family != ref_family) {
                continue;
            }
            if (!ref_low_quality && low_quality) continue;
            filtered.push_back(id);
            if (dir_hash == ref_dir_hash) {
                same_dir = id;
                ++same_dir_count;
            }
        }

        resolved = import_resolver_.resolve_symbol_reference(
            owner_fid, name, filtered,
            [&s](SymbolID id) { return s.symbols.get(id); },
            ref.foreign_receiver || typed_receiver_miss);

        // Ambiguous-name fallback: no decisive import/same-file/export
        // evidence. Package proximity breaks the tie — a unique candidate in
        // the caller's own directory is the target (Go package = directory).
        // Failing that, a unique eligible candidate links. Anything still
        // ambiguous builds NO edge: reach/depended_on_by computed over
        // guessed edges is noise, and a missing edge is the cheaper error.
        // Foreign-receiver calls of unknown type never take this guess at
        // all — `x.Add()` linking to the one `Add` the corpus happens to
        // index is exactly the edge class that inflated LOAD BEARING reach.
        if (resolved == 0 && !ref.foreign_receiver &&
            !typed_receiver_miss) {
            if (same_dir_count == 1) {
                resolved = same_dir;
            } else if (filtered.size() == 1) {
                resolved = filtered[0];
            }
        }
    }

    reference_cache_[cache_key] = resolved;
    return resolved;
}

void ReferenceTracker::update_reference_stats(Snapshot& s) {
    auto ids = s.symbols.get_ids();
    for (SymbolID id : ids) {
        update_reference_stats_for_symbol(s, id);
    }

    // Update global stats.
    absl::flat_hash_map<FileID, bool> files_seen;
    int sym_refs = 0;
    for (const auto& [sym_id, refs] : s.incoming_refs) {
        sym_refs += static_cast<int>(refs.size());
    }
    for (const auto& [sym_id, refs] : s.outgoing_refs) {
        sym_refs += static_cast<int>(refs.size());
    }
    s.for_each_live_ref([&](FileID fid, uint32_t, const StoredRef&) {
        files_seen[fid] = true;
    });

    s.stats.total_references = static_cast<int>(s.live_ref_count());
    s.stats.total_symbols = s.symbols.size();
    s.stats.files_with_refs = static_cast<int>(files_seen.size());
    s.stats.symbol_refs = sym_refs;
}

void ReferenceTracker::update_reference_stats_for_symbol(Snapshot& s,
                                                         SymbolID symbol_id) {
    const EnhancedSymbol* before = s.symbols.get(symbol_id);
    if (before == nullptr) return;

    std::span<const uint64_t> incoming_ids;
    std::span<const uint64_t> outgoing_ids;

    if (auto it = s.incoming_refs.find(symbol_id);
        it != s.incoming_refs.end()) {
        incoming_ids = it->second;
    }
    if (auto it = s.outgoing_refs.find(symbol_id);
        it != s.outgoing_refs.end()) {
        outgoing_ids = it->second;
    }

    // Counts only — the Reference objects stay in s.references; readers
    // that need them fetch via get_symbol_references (ID-based, on demand).
    const auto incoming = static_cast<int>(incoming_ids.size());
    const auto outgoing = static_cast<int>(outgoing_ids.size());
    if (before->incoming_ref_count == incoming &&
        before->outgoing_ref_count == outgoing) {
        return;
    }
    EnhancedSymbol* sym = s.symbols.get_mutable(symbol_id);
    sym->incoming_ref_count = incoming;
    sym->outgoing_ref_count = outgoing;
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
