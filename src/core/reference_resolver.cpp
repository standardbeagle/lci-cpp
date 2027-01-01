#include <lci/core/reference_tracker.h>

#include <absl/container/inlined_vector.h>
#include <lci/path_classifier.h>  // canonical test/example/vendored tagging

#include <algorithm>
#include <functional>
#include <span>
#include <string>
#include <utility>

#include "reference_internal.h"

// Finds what a reference joins: the symbol it stands in, and its target.

namespace lci {

namespace {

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

ReferenceTracker::FileResolutionMeta ReferenceTracker::resolution_meta(
    std::string_view path) const {
    return {language_family_for_path(path),
            is_low_quality_path(attr_registry(), path), dir_hash_of_path(path),
            dir_base_of_path(path), file_stem_of_path(path)};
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

}  // namespace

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

namespace {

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

}  // namespace lci
