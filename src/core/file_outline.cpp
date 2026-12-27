#include <lci/core/file_outline.h>

#include <algorithm>
#include <string>

#include <absl/strings/ascii.h>

#include <lci/core/symbol_filter.h>

namespace lci {

namespace {

/// Every key ends in a (line, column, name) tiebreaker, so the order is total
/// and the same on every run.
void sort_enhanced_symbols(
    std::vector<const EnhancedSymbol*>& symbols,
    std::string_view sort_by) {
    auto tiebreak = [](const EnhancedSymbol* a, const EnhancedSymbol* b) {
        if (a->symbol.line != b->symbol.line)
            return a->symbol.line < b->symbol.line;
        if (a->symbol.column != b->symbol.column)
            return a->symbol.column < b->symbol.column;
        return a->symbol.name < b->symbol.name;
    };
    const std::string low = absl::AsciiStrToLower(sort_by);
    if (low == "name") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const EnhancedSymbol* a, const EnhancedSymbol* b) {
                      if (a->symbol.name != b->symbol.name)
                          return a->symbol.name < b->symbol.name;
                      return tiebreak(a, b);
                  });
    } else if (low == "type") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const EnhancedSymbol* a, const EnhancedSymbol* b) {
                      auto at = to_string(a->symbol.type);
                      auto bt = to_string(b->symbol.type);
                      if (at != bt) return at < bt;
                      return tiebreak(a, b);
                  });
    } else if (low == "complexity") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const EnhancedSymbol* a, const EnhancedSymbol* b) {
                      if (a->complexity != b->complexity)
                          return a->complexity > b->complexity;
                      return tiebreak(a, b);
                  });
    } else if (low == "refs") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const EnhancedSymbol* a, const EnhancedSymbol* b) {
                      if (a->incoming_ref_count != b->incoming_ref_count)
                          return a->incoming_ref_count >
                                 b->incoming_ref_count;
                      return tiebreak(a, b);
                  });
    } else {
        // Default: sort by line (tiebreak covers column + name).
        std::sort(symbols.begin(), symbols.end(), tiebreak);
    }
}

}  // namespace

FileOutline build_file_outline(
    const std::vector<ReferenceTracker::Snapshot::SymbolHandle>& file_symbols,
    const FileOutlineQuery& query) {
    FileOutline out;
    out.symbols.reserve(file_symbols.size());
    for (const auto& sym : file_symbols) {
        if (!sym) continue;
        if (!kind_matches(sym->symbol.type, query.kinds)) continue;
        if (query.exported.has_value() &&
            *query.exported != sym->is_exported) {
            continue;
        }
        if (sym->symbol.is_local && !query.include_locals) {
            ++out.locals_left_out;
            continue;
        }
        out.symbols.push_back(sym.get());
    }
    sort_enhanced_symbols(out.symbols, query.sort);
    return out;
}

FileOutlineStats file_outline_stats(
    const std::vector<ReferenceTracker::Snapshot::SymbolHandle>& file_symbols) {
    FileOutlineStats out;
    out.symbols = static_cast<int>(file_symbols.size());
    int total_complexity = 0;
    int with_complexity = 0;
    for (const auto& sym : file_symbols) {
        if (!sym) continue;
        if (sym->is_exported) ++out.exported;
        switch (sym->symbol.type) {
            case SymbolType::Function:
            case SymbolType::Method:
                ++out.functions;
                if (sym->complexity > 0) {
                    total_complexity += sym->complexity;
                    ++with_complexity;
                    out.max_complexity =
                        std::max(out.max_complexity, sym->complexity);
                }
                break;
            case SymbolType::Type:
            case SymbolType::Struct:
            case SymbolType::Interface:
            case SymbolType::Class:
            case SymbolType::Enum:
                ++out.types;
                break;
            default:
                break;
        }
    }
    if (with_complexity > 0) {
        out.avg_complexity =
            static_cast<double>(total_complexity) / with_complexity;
    }
    return out;
}

}  // namespace lci
