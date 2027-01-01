#pragma once

// What the files of ReferenceTracker share: its writes (reference_tracker.cpp),
// the resolver (reference_resolver.cpp) and its queries (reference_queries.cpp).

#include <cstdint>
#include <string>

#include <lci/symbol.h>

namespace lci {

// FNV-1a constants for 64-bit hash.
inline constexpr uint64_t kFnvOffset64 = 14695981039346656037ULL;
inline constexpr uint64_t kFnvPrime64 = 1099511628211ULL;

/// True when a symbol of this type can be the callee of a Call reference:
/// functions/methods/constructors, plus type-like symbols (constructor
/// calls resolve to the type). Variables/fields/parameters that merely
/// share the name are not callable definitions.
inline bool is_callable_definition(SymbolType t) {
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

/// The receiver_type WRITER the field never had: the /list-symbols
/// receiver filter compares against EnhancedSymbol::receiver_type, and
/// with no writer it silently matched nothing. Derivation mirrors the
/// matcher (symbol_matches_receiver_type): Go methods from the signature
/// receiver, class-language methods from the NEAREST enclosing
/// Class/Struct scope (chains are ordered outermost-first, so scan from
/// the back). Top-level symbols stay "" -- absence keeps its meaning.
std::string derive_receiver_type(const EnhancedSymbol& es);

}  // namespace lci
