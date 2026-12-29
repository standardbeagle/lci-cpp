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

// ---------------------------------------------------------------------------
// C/C++ additional extraction
// ---------------------------------------------------------------------------

void UnifiedExtractor::extract_preproc_include(TSNode node) {
    TSNode path_node = ts_node_child_by_field_name(
        node, "path", static_cast<uint32_t>(std::strlen("path")));
    if (ts_node_is_null(path_node)) return;

    std::string_view path = node_text(path_node);
    // Remove surrounding quotes and angle brackets
    if (path.size() >= 2) {
        char first = path.front();
        if (first == '"' || first == '\'' || first == '<') {
            path = path.substr(1, path.size() - 2);
        }
    }
    add_import(path, node);
}

}  // namespace lci::parser
