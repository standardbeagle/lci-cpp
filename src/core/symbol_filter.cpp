#include <lci/core/symbol_filter.h>

#include <algorithm>
#include <tuple>

#include <lci/core/text.h>

namespace lci {

namespace {

// A broad file name must not answer with the whole repository.
constexpr size_t kMaxAmbiguousPaths = 20;

bool equals_ci(std::string_view a, std::string_view b) {
    return a.size() == b.size() && text::ascii_contains_ci(a, b);
}

}  // namespace

bool kind_matches(SymbolType type, const std::vector<SymbolType>& kinds) {
    return kinds.empty() ||
           std::find(kinds.begin(), kinds.end(), type) != kinds.end();
}

bool SymbolFilter::matches(const EnhancedSymbol& sym) const {
    const int params = static_cast<int>(sym.parameter_count);
    if (!kind_matches(sym.symbol.type, kinds)) return false;
    if (exported && *exported != sym.is_exported) return false;
    if (!name.empty() && !text::ascii_contains_ci(sym.symbol.name, name))
        return false;
    if (!receiver.empty() && !equals_ci(sym.receiver_type, receiver))
        return false;
    if (min_complexity && sym.complexity < *min_complexity) return false;
    if (max_complexity && sym.complexity > *max_complexity) return false;
    if (min_params && params < *min_params) return false;
    if (max_params && params > *max_params) return false;
    return true;
}

std::optional<FileChoice> choose_file(std::vector<FileCandidate> candidates) {
    if (candidates.empty()) return std::nullopt;
    std::sort(candidates.begin(), candidates.end(),
              [](const FileCandidate& a, const FileCandidate& b) {
                  return std::tie(a.path, a.id) < std::tie(b.path, b.id);
              });
    FileChoice out;
    out.id = candidates.front().id;
    out.path = candidates.front().path;
    if (candidates.size() == 1) return out;
    out.ambiguous_total = candidates.size();
    const size_t shown = std::min(candidates.size(), kMaxAmbiguousPaths);
    out.ambiguous.reserve(shown);
    for (size_t i = 0; i < shown; ++i)
        out.ambiguous.push_back(std::move(candidates[i].path));
    return out;
}

}  // namespace lci
