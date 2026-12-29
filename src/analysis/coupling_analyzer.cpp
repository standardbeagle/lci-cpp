#include <lci/analysis/coupling_analyzer.h>

#include <lci/reference.h>
#include <lci/git/analyzer.h>
#include <lci/core/text.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>

namespace lci {

namespace {

bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

}  // namespace

double prefix_cohesion(const std::vector<const EnhancedSymbol*>& syms) {
    if (syms.empty()) return 0.0;

    absl::flat_hash_map<std::string, int> prefix_counts;
    for (const auto* sym : syms) {
        auto pos = sym->symbol.name.find('_');
        std::string prefix = (pos != std::string::npos)
            ? text::ascii_lower(sym->symbol.name.substr(0, pos))
            : text::ascii_lower(sym->symbol.name);
        prefix_counts[prefix]++;
    }

    int max_count = 0;
    for (const auto& [_, count] : prefix_counts) {
        if (count > max_count) max_count = count;
    }
    return static_cast<double>(max_count) / static_cast<double>(syms.size());
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

bool CouplingAnalyzer::is_code_file(std::string_view path) {
    auto dot = path.rfind('.');
    if (dot == std::string_view::npos) return false;

    std::string ext = text::ascii_lower(path.substr(dot));

    static const std::string_view code_exts[] = {
        ".go",  ".js",    ".ts",  ".tsx",   ".jsx",  ".py",
        ".pyx", ".pxd",
        ".java", ".rs",   ".c",   ".cpp",   ".h",    ".hpp",
        ".cs",  ".rb",    ".php", ".swift", ".kt",   ".scala",
        ".ex",  ".exs",
        // zls audit: .zig missing here zeroed MODULES and coupling for the
        // whole language; .kts/.cc/.cxx/.hh/.hxx close the same gap for
        // Kotlin scripts and alternate C++ spellings the indexer accepts.
        ".zig", ".kts",   ".cc",  ".cxx",   ".hh",   ".hxx",
    };
    for (auto e : code_exts) {
        if (ext == e) return true;
    }
    return false;
}

std::string CouplingAnalyzer::get_package_name(std::string_view file_path,
                                                std::string_view project_root) {
    std::string rel =
        git::normalize_rel(std::string(file_path), std::string(project_root));

    auto dir = std::filesystem::path(rel).parent_path().string();
    if (dir.empty() || dir == ".") return "(root)";
    return dir;
}

void CouplingAnalyzer::set_exclude_patterns(std::vector<std::string> patterns) {
    exclude_patterns_ = std::move(patterns);
}

bool CouplingAnalyzer::is_excluded(std::string_view name) const {
    for (const auto& pat : exclude_patterns_) {
        if (contains(name, pat)) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Main analysis
// ---------------------------------------------------------------------------

CouplingAnalyzer::CouplingResult CouplingAnalyzer::analyze(
    const std::vector<FileSymbolData>& files,
    std::string_view project_root,
    const std::function<std::vector<SymbolID>(SymbolID)>& targets_of) const {

    CouplingMetrics coupling;
    CohesionMetrics cohesion;

    // Map each symbol to its package and count symbols per package.
    absl::flat_hash_map<const EnhancedSymbol*, std::string> sym_to_pkg;
    absl::flat_hash_map<std::string, int> pkg_symbol_count;

    for (const auto& file : files) {
        if (!is_code_file(file.path)) continue;
        std::string pkg = get_package_name(file.path, project_root);
        for (const auto* sym : file.symbols) {
            sym_to_pkg[sym] = pkg;
            pkg_symbol_count[pkg]++;
        }
    }

    // Count cross-package references using outgoing refs.
    // packageDeps[source][target] = count
    absl::flat_hash_map<std::string, absl::flat_hash_map<std::string, int>> pkg_deps;
    for (const auto& [pkg, _] : pkg_symbol_count) {
        pkg_deps[pkg];  // ensure entry exists
    }

    // Build a symbol-id to package mapping for resolving targets.
    absl::flat_hash_map<SymbolID, std::string> id_to_pkg;
    for (const auto& [sym, pkg] : sym_to_pkg) {
        id_to_pkg[sym->id] = pkg;
    }

    // Afferent (incoming) counts are accumulated in the same pass that builds
    // the dependency edges. The per-package loop below used to re-scan every
    // package's dep map to find its incoming edges -- O(packages x edges) for
    // a number that each edge already carries.
    // Ca is the number of distinct DEPENDING PACKAGES, not the raw edge
    // count: pocketbase reported core depended_on_by=1388 (edges) against
    // ~30 real depending packages, which read as inflation to every audit.
    absl::flat_hash_map<std::string, absl::flat_hash_set<std::string>>
        afferent_pkgs;
    for (const auto& [sym, src_pkg] : sym_to_pkg) {
        for (SymbolID target : targets_of(sym->id)) {
            auto it = id_to_pkg.find(target);
            if (it != id_to_pkg.end()) {
                pkg_deps[src_pkg][it->second]++;
                if (it->second != src_pkg)
                    afferent_pkgs[it->second].insert(src_pkg);
            }
        }
    }

    // Calculate metrics for each package.
    double total_coupling = 0.0;
    double max_coupling = 0.0;
    double total_cohesion_val = 0.0;
    double min_cohesion = 1.0;
    std::vector<std::string> low_cohesion_pkgs;
    int pkg_count = 0;

    for (const auto& [pkg, deps] : pkg_deps) {
        ++pkg_count;
        int symbol_count = pkg_symbol_count[pkg];

        // Internal refs (self-references)
        int internal_refs = 0;
        if (auto it = deps.find(pkg); it != deps.end()) {
            internal_refs = it->second;
        }

        // Efferent edges feed cohesion/normalized coupling; the Ce METRIC
        // is the distinct package count (textbook Martin coupling).
        int efferent_edges = 0;
        int efferent = 0;
        for (const auto& [target, count] : deps) {
            if (target != pkg) {
                efferent_edges += count;
                ++efferent;
            }
        }

        // Afferent (distinct packages depending on this one).
        int afferent = 0;
        if (auto it = afferent_pkgs.find(pkg); it != afferent_pkgs.end()) {
            afferent = static_cast<int>(it->second.size());
        }

        coupling.afferent_coupling[pkg] = afferent;
        coupling.efferent_coupling[pkg] = efferent;

        // Instability: I = Ce / (Ca + Ce)
        double total_for_pkg = static_cast<double>(afferent + efferent);
        double inst = 0.5;
        if (total_for_pkg > 0.0) {
            inst = static_cast<double>(efferent) / total_for_pkg;
        }
        coupling.instability[pkg] = inst;

        // Normalized coupling score (edge-based, unchanged semantics)
        double norm_coupling = 0.0;
        if (symbol_count > 0) {
            norm_coupling = static_cast<double>(efferent_edges) /
                            static_cast<double>(symbol_count * 5);
            if (norm_coupling > 1.0) norm_coupling = 1.0;
        }
        coupling.module_coupling[pkg] = norm_coupling;
        total_coupling += norm_coupling;
        if (norm_coupling > max_coupling) max_coupling = norm_coupling;

        // Cohesion: ratio of internal refs to total outgoing refs (edges)
        int total_refs = internal_refs + efferent_edges;
        double coh = 0.5;
        if (total_refs > 0) {
            coh = static_cast<double>(internal_refs) / static_cast<double>(total_refs);
        }
        cohesion.relational_cohesion[pkg] = coh;
        total_cohesion_val += coh;
        if (coh < min_cohesion) min_cohesion = coh;

        if (coh < 0.3 && !is_excluded(pkg)) {
            low_cohesion_pkgs.push_back(pkg);
        }
    }

    if (pkg_count > 0) {
        coupling.average_coupling = total_coupling / static_cast<double>(pkg_count);
        cohesion.average_cohesion = total_cohesion_val / static_cast<double>(pkg_count);
    }
    coupling.max_coupling = max_coupling;
    // No measured package leaves the 1.0 initializer: an empty population
    // has no minimum, and "min=1.00 avg=0.00" read as a broken instrument.
    cohesion.min_cohesion = pkg_symbol_count.empty() ? 0.0 : min_cohesion;

    // Sort low cohesion by value and limit to 5
    // Package name breaks cohesion ties: low_cohesion_pkgs was collected by
    // walking a hash map and is truncated to 5, so without a total order the
    // reported worst-five varied run to run (Karpathy rule 4).
    std::sort(low_cohesion_pkgs.begin(), low_cohesion_pkgs.end(),
              [&cohesion](const std::string& a, const std::string& b) {
                  double ca = cohesion.relational_cohesion[a];
                  double cb = cohesion.relational_cohesion[b];
                  if (ca != cb) return ca < cb;
                  return a < b;
              });
    if (low_cohesion_pkgs.size() > 5) {
        low_cohesion_pkgs.resize(5);
    }
    cohesion.low_cohesion_modules = std::move(low_cohesion_pkgs);

    return {std::move(coupling), std::move(cohesion)};
}

}  // namespace lci
