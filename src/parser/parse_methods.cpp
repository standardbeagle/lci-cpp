#include <lci/parser/parser.h>
#include "unified_extractor_internal.h"
#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>

namespace lci::parser {

// ---------------------------------------------------------------------------
// Java extraction
// ---------------------------------------------------------------------------

void UnifiedExtractor::extract_constructor_declaration(TSNode node) {
    TSNode name = field(node, "name");
    // The C# grammar takes a call under `#if` for a constructor.
    if (lang_ == LangId::CSharp && !ts_node_is_null(name)) {
        const std::string_view owner = enclosing_type_name(node);
        if (!owner.empty() && node_text(name) != owner) return;
    }
    add_declaration(node, name, SymbolType::Constructor,
                    BlockType::Constructor);
}

}  // namespace lci::parser
