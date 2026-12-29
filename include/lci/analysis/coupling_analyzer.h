#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <lci/analysis/codebase_intelligence_types.h>
#include <lci/symbol.h>

namespace lci {

/// Prefix-based cohesion for a set of symbols: the share of them that have the
/// most frequent name prefix (the text before the first '_').
double prefix_cohesion(const std::vector<const EnhancedSymbol*>& syms);

/// Computes coupling and cohesion metrics at the package level.
///
/// Groups files by directory, counts inter-package references, and
/// calculates afferent/efferent coupling, instability, and cohesion.
/// Ported from Go: codebase_intelligence_coupling.go
class CouplingAnalyzer {
  public:
    CouplingAnalyzer() = default;

    /// Returns true if the file extension indicates source code.
    static bool is_code_file(std::string_view path);

    /// Extracts the package (directory) name relative to root.
    static std::string get_package_name(std::string_view file_path,
                                        std::string_view project_root);

    /// Computes coupling and cohesion metrics from file/symbol data.
    struct CouplingResult {
        CouplingMetrics coupling;
        CohesionMetrics cohesion;
    };

    /// `targets_of` supplies each symbol's resolved outgoing reference
    /// targets (typically ReferenceTracker::get_outgoing_target_symbols).
    /// Required, same contract as build_detailed's callees_of: it comes from
    /// a live index, and defaulting it would silently zero all coupling.
    CouplingResult analyze(
        const std::vector<FileSymbolData>& files,
        std::string_view project_root,
        const std::function<std::vector<SymbolID>(SymbolID)>& targets_of)
        const;

    /// Sets exclusion patterns for filtering test packages.
    void set_exclude_patterns(std::vector<std::string> patterns);

  private:
    std::vector<std::string> exclude_patterns_;

    bool is_excluded(std::string_view name) const;
};

}  // namespace lci
