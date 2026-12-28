#pragma once

#include <nlohmann/json_fwd.hpp>

#include <lci/symbol.h>

namespace lci {

class MasterIndex;

/// Adds the first lines of a symbol's body to its answer, as `source_excerpt`
/// with a `source_hint`. Nothing when the index does not hold the content.
void attach_source_excerpt(nlohmann::json& answer, const EnhancedSymbol& sym,
                           const MasterIndex& index);

}  // namespace lci
