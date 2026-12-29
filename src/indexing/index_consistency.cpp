#include <lci/indexing/index_consistency.h>

#include <lci/indexing/master_index.h>

#include <utility>

#include <absl/container/flat_hash_set.h>

namespace lci {

namespace {

/// One named check of a report.
class Check {
  public:
    Check(IndexConsistencyReport& report, std::string name)
        : report_(report), at_(report.checks.size()) {
        report_.checks.push_back({std::move(name), 0, 0});
    }

    void examined() { ++report_.checks[at_].checked; }

    void violation(const std::string& what) {
        auto& check = report_.checks[at_];
        ++check.violations;
        if (report_.samples.size() <
            IndexConsistencyReport::kMaxViolationSamples) {
            report_.samples.push_back(check.name + ": " + what);
        }
    }

  private:
    IndexConsistencyReport& report_;
    size_t at_;
};

std::string num(uint64_t value) { return std::to_string(value); }

// path -> id and id -> path are inverse maps of each other.
void check_file_map(const FileSnapshot& files, IndexConsistencyReport& report) {
    Check check(report, "file_map_bijective");
    for (const auto& [path, id] : files.file_map) {
        check.examined();
        const auto it = files.reverse_file_map.find(id);
        if (it == files.reverse_file_map.end()) {
            check.violation(path + " -> file " + num(id) +
                            " has no reverse entry");
        } else if (it->second != path) {
            check.violation("file " + num(id) + " maps back to " + it->second +
                            ", not " + path);
        }
    }
    for (const auto& [id, path] : files.reverse_file_map) {
        if (files.file_map.contains(path)) continue;
        check.examined();
        check.violation("file " + num(id) + " (" + path +
                        ") is missing from the path map");
    }
}

// Every symbol is stored under its own id, belongs to an indexed file, and
// counts as many references as its lists hold.
void check_symbols(const FileSnapshot& files,
                   const ReferenceTracker::Snapshot& refs,
                   IndexConsistencyReport& report) {
    Check ids(report, "symbol_file_ids");
    Check counts(report, "symbol_ref_counts");
    refs.symbols.range([&](SymbolID key, const EnhancedSymbol& sym) {
        ids.examined();
        const std::string who = "symbol " + num(key) + " (" + sym.symbol.name +
                                ")";
        if (sym.id != key) ids.violation(who + " carries id " + num(sym.id));
        if (!files.reverse_file_map.contains(sym.symbol.file_id)) {
            ids.violation(who + " names unindexed file " +
                          num(sym.symbol.file_id));
        }
        counts.examined();
        const auto length = [&](const auto& lists) -> size_t {
            const auto it = lists.find(key);
            return it == lists.end() ? 0 : it->second.size();
        };
        const size_t in = length(refs.incoming_refs);
        const size_t out = length(refs.outgoing_refs);
        if (static_cast<size_t>(sym.incoming_ref_count) != in ||
            static_cast<size_t>(sym.outgoing_ref_count) != out) {
            counts.violation(who + " counts in=" +
                             std::to_string(sym.incoming_ref_count) + " out=" +
                             std::to_string(sym.outgoing_ref_count) +
                             ", its lists hold in=" + num(in) +
                             " out=" + num(out));
        }
        return true;
    });
}

// The per-file symbol lists hold each stored symbol once, under its file.
void check_symbols_by_file(const FileSnapshot& files,
                           const ReferenceTracker::Snapshot& refs,
                           IndexConsistencyReport& report) {
    Check check(report, "symbols_by_file_index");
    int64_t listed = 0;
    absl::flat_hash_set<SymbolID> seen;
    for (const auto& [file_id, path] : files.reverse_file_map) {
        for (SymbolID id : refs.symbols.get_symbols_by_file(file_id)) {
            check.examined();
            ++listed;
            if (!seen.insert(id).second) {
                check.violation(path + " lists symbol " + num(id) + " again");
            }
            const EnhancedSymbol* sym = refs.symbols.get(id);
            if (sym == nullptr) {
                check.violation(path + " lists missing symbol " + num(id));
            } else if (sym->symbol.file_id != file_id) {
                check.violation(path + " lists symbol " + num(id) +
                                " of file " + num(sym->symbol.file_id));
            }
        }
    }
    if (listed != refs.symbols.size()) {
        check.violation("per-file lists hold " + std::to_string(listed) +
                        " symbols, the store holds " +
                        std::to_string(refs.symbols.size()));
    }
}

// Every live reference is of an indexed file, and the symbols at its ends are
// stored.
void check_reference_endpoints(const FileSnapshot& files,
                               const ReferenceTracker::Snapshot& refs,
                               IndexConsistencyReport& report) {
    Check check(report, "reference_endpoints");
    refs.for_each_live_ref(
        [&](FileID file_id, uint32_t local, const StoredRef& ref) {
            check.examined();
            const auto who = [&] {
                return "reference " + num(file_id) + ":" + num(local);
            };
            if (!files.reverse_file_map.contains(file_id)) {
                check.violation(who() + " is of an unindexed file");
            }
            if (ref.source_symbol != 0 &&
                refs.symbols.get(ref.source_symbol) == nullptr) {
                check.violation(who() + " has missing source " +
                                num(ref.source_symbol));
            }
            if (ref.target_symbol != 0 &&
                refs.symbols.get(ref.target_symbol) == nullptr) {
                check.violation(who() + " has missing target " +
                                num(ref.target_symbol));
            }
        });
}

// A symbol's incoming list holds only live references to it, its outgoing
// list only live references from it.
void check_adjacency(const ReferenceTracker::Snapshot& refs,
                     IndexConsistencyReport& report) {
    Check check(report, "reference_adjacency");
    const auto walk = [&](const auto& lists, bool incoming) {
        const std::string direction = incoming ? "incoming" : "outgoing";
        for (const auto& [symbol, ref_ids] : lists) {
            for (uint64_t ref_id : ref_ids) {
                check.examined();
                const StoredRef* ref = refs.find_ref(ref_id);
                const auto who = [&] {
                    return direction + " list of symbol " + num(symbol) +
                           " holds reference " + num(ref_id);
                };
                if (ref == nullptr) {
                    check.violation(who() + ", which is gone");
                } else if ((incoming ? ref->target_symbol
                                     : ref->source_symbol) != symbol) {
                    check.violation(who() + " of another symbol");
                }
            }
        }
    };
    walk(refs.incoming_refs, true);
    walk(refs.outgoing_refs, false);
}

// The stored totals equal what is stored.
void check_totals(const ReferenceTracker::Snapshot& refs,
                  IndexConsistencyReport& report) {
    Check check(report, "stats_totals");
    check.examined();
    if (refs.stats.total_symbols != refs.symbols.size()) {
        check.violation("total_symbols is " +
                        std::to_string(refs.stats.total_symbols) +
                        ", the store holds " +
                        std::to_string(refs.symbols.size()));
    }
    check.examined();
    const size_t live = refs.live_ref_count();
    if (static_cast<size_t>(refs.stats.total_references) != live) {
        check.violation("total_references is " +
                        std::to_string(refs.stats.total_references) +
                        ", live references are " + num(live));
    }
}

}  // namespace

IndexConsistencyReport check_index_consistency(
    const FileSnapshot& files, const ReferenceTracker::Snapshot& refs) {
    IndexConsistencyReport report;
    check_file_map(files, report);
    check_symbols(files, refs, report);
    check_symbols_by_file(files, refs, report);
    check_reference_endpoints(files, refs, report);
    check_adjacency(refs, report);
    check_totals(refs, report);
    return report;
}

IndexConsistencyReport MasterIndex::check_consistency() const {
    // Only the two pins need one generation; the walk runs on them afterwards,
    // so a commit during it does not start it anew.
    const auto [files, refs] = read_one_generation([&] {
        return std::pair{load_snapshot(), ref_tracker_.pin()};
    });
    return check_index_consistency(*files, *refs);
}

}  // namespace lci
