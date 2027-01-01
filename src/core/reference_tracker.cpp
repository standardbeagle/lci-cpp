#include <lci/core/reference_tracker.h>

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

#include "reference_internal.h"

namespace lci {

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

}  // namespace lci
