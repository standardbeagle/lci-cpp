// Health-analyzer bridge for symbol_contract_test.cpp (separate TU: see the
// declaration there for why).
#include <lci/analysis/health_analyzer.h>
#include <lci/symbol.h>

#include <vector>

namespace lci {

int contract_health_method_count(
    const std::vector<const EnhancedSymbol*>& symbols,
    const EnhancedSymbol& parent) {
    return HealthAnalyzer::count_child_methods(symbols, parent);
}

}  // namespace lci
