#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves Java only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

void UnifiedExtractor::process_java_reference(TSNode node,
                                              std::string_view node_type) {
    // Local type env: this -> enclosing class; typed params; `T x` /
    // `T x = new T()` locals (the declared type is authoritative either way).
    if (node_type == "method_declaration" ||
        node_type == "constructor_declaration") {
        seed_method_types(node);
        return;
    }
    if (node_type == "local_variable_declaration") {
        TSNode ty = ts_node_child_by_field_name(node, "type",
                                                static_cast<uint32_t>(4));
        TSNode dcl = ts_node_child_by_field_name(node, "declarator",
                                                 static_cast<uint32_t>(10));
        if (!ts_node_is_null(ty) && !ts_node_is_null(dcl)) {
            TSNode nm = ts_node_child_by_field_name(dcl, "name",
                                                    static_cast<uint32_t>(4));
            if (!ts_node_is_null(nm)) {
                std::string tn = js_bare_type(node_text(ty));
                if (!tn.empty())
                    local_var_types_[std::string(node_text(nm))] = tn;
            }
        }
        return;
    }

    if (node_type == "object_creation_expression") {
        add_constructor_call(node);
    } else if (node_type == "method_invocation") {
        TSNode name = ts_node_child_by_field_name(node, "name",
                                                  static_cast<uint32_t>(4));
        if (ts_node_is_null(name)) return;
        Reference cref =
            create_call_reference(name, node);
        TSNode obj = ts_node_child_by_field_name(node, "object",
                                                 static_cast<uint32_t>(6));
        std::string_view recv = ts_node_is_null(obj) ? std::string_view("this")
                                                      : node_text(obj);
        add_qualified_call(std::move(cref), recv, node_text(name));
    }
}

}  // namespace lci::parser
