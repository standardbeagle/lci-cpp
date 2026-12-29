#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>

namespace lci::parser {

// ---------------------------------------------------------------------------
// Type relationship extraction (implements, extends, embeds)
// ---------------------------------------------------------------------------

void UnifiedExtractor::process_type_relationships(
    TSNode node, std::string_view node_type) {
    if (lang_ == LangId::Go) {
        process_go_type_relationships(node, node_type);
    } else if (is_js_ts()) {
        process_js_type_relationships(node, node_type);
    } else if (lang_ == LangId::Python) {
        process_python_type_relationships(node, node_type);
    } else if (lang_ == LangId::PHP) {
        process_php_type_relationships(node, node_type);
    }
}

}  // namespace lci::parser
