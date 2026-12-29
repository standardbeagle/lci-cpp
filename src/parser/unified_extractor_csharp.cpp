#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves C# only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

// What C# gives a declaration that names no access modifier: a member of an
// interface is public, any other member (nested types included) is private,
// a type outside of a type is internal. Default when the source of this node
// does not settle it: a `partial` type may name its modifier in another part
// (a partial member may not), and an explicit interface implementation is
// callable through the interface.
SymbolVisibility UnifiedExtractor::csharp_default_visibility(TSNode node) {
    const std::string_view type = get_node_type(node);
    const bool is_type =
        type == "class_declaration" || type == "struct_declaration" ||
        type == "interface_declaration" || type == "enum_declaration" ||
        type == "record_declaration" ||
        type == "record_struct_declaration" || type == "delegate_declaration";
    if (!is_type && type != "field_declaration" &&
        type != "event_field_declaration" && type != "event_declaration" &&
        type != "property_declaration" && type != "indexer_declaration" &&
        type != "method_declaration" && type != "constructor_declaration") {
        return SymbolVisibility::Default;
    }
    const uint32_t count = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_named_child(node, i);
        const std::string_view ct = get_node_type(child);
        if (ct == "explicit_interface_specifier" ||
            (is_type && ct == "modifier" && node_text(child) == "partial")) {
            return SymbolVisibility::Default;
        }
    }
    TSNode list = ts_node_parent(node);
    if (!ts_node_is_null(list) && get_node_type(list) == "declaration_list") {
        TSNode owner = ts_node_parent(list);
        const std::string_view ot =
            ts_node_is_null(owner) ? std::string_view{} : get_node_type(owner);
        if (ot == "interface_declaration") return SymbolVisibility::Public;
        if (ot == "class_declaration" || ot == "struct_declaration" ||
            ot == "record_declaration" || ot == "record_struct_declaration") {
            return SymbolVisibility::Private;
        }
    }
    return is_type ? SymbolVisibility::Internal : SymbolVisibility::Default;
}

std::string_view UnifiedExtractor::enclosing_type_name(TSNode node) {
    for (TSNode up = ts_node_parent(node); !ts_node_is_null(up);
         up = ts_node_parent(up)) {
        const std::string_view type = get_node_type(up);
        if (type != "class_declaration" && type != "struct_declaration" &&
            type != "record_declaration" && type != "interface_declaration" &&
            type != "record_struct_declaration") {
            continue;
        }
        TSNode name = ts_node_child_by_field_name(
            up, "name", static_cast<uint32_t>(std::strlen("name")));
        return ts_node_is_null(name) ? std::string_view{} : node_text(name);
    }
    return {};
}

void UnifiedExtractor::extract_using_directive(TSNode node) {
    // C# using directive: extract the qualified name
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        std::string_view ct = get_node_type(child);
        if (ct == "qualified_name" || ct == "identifier") {
            add_import(node_text(child), node);
            return;
        }
    }
}

// One symbol per declarator of a C# field or event declaration:
// `int a, b;` declares two. Each symbol keeps the declaration's span.
void UnifiedExtractor::extract_csharp_declarators(TSNode node,
                                                  SymbolType type) {
    const TSPoint start = declaration_start(node);
    const TSPoint end = ts_node_end_point(node);
    TSNode declaration = first_named_child_typed(node, "variable_declaration");
    if (ts_node_is_null(declaration)) return;
    const uint32_t count = ts_node_named_child_count(declaration);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode declarator = ts_node_named_child(declaration, i);
        if (get_node_type(declarator) != "variable_declarator") continue;
        TSNode name = first_named_child_typed(declarator, "identifier");
        if (ts_node_is_null(name)) continue;
        add_symbol(node_text(name), type, start, end);
    }
}

void UnifiedExtractor::extract_event(TSNode node) {
    extract_csharp_declarators(node, SymbolType::Event);
}

void UnifiedExtractor::extract_csharp_field(TSNode node) {
    extract_csharp_declarators(node, SymbolType::Field);
}

void UnifiedExtractor::process_csharp_reference(TSNode node,
                                                std::string_view node_type) {
    if (node_type == "method_declaration" ||
        node_type == "constructor_declaration") {
        seed_method_types(node);
        return;
    }
    if (node_type == "variable_declaration") {
        // `T x = ...;` — the declared type is authoritative; for `var x = new
        // T()` fall to the object_creation type on the declarator value.
        TSNode ty = ts_node_child_by_field_name(node, "type",
                                                static_cast<uint32_t>(4));
        if (ts_node_is_null(ty)) return;
        std::string tn = js_bare_type(node_text(ty));
        bool is_var = (node_text(ty) == "var");
        uint32_t n = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode d = ts_node_named_child(node, i);
            if (std::string_view(ts_node_type(d)) != "variable_declarator")
                continue;
            TSNode nm = ts_node_child_by_field_name(d, "name",
                                                    static_cast<uint32_t>(4));
            if (ts_node_is_null(nm)) nm = ts_node_named_child(d, 0);
            if (ts_node_is_null(nm)) continue;
            std::string vt = tn;
            if (is_var) {
                vt.clear();
                uint32_t dc = ts_node_named_child_count(d);
                for (uint32_t k = 0; k < dc; ++k) {
                    TSNode v = ts_node_named_child(d, k);
                    if (std::string_view(ts_node_type(v)) ==
                        "object_creation_expression") {
                        TSNode ot = ts_node_child_by_field_name(
                            v, "type", static_cast<uint32_t>(4));
                        if (!ts_node_is_null(ot)) vt = js_bare_type(node_text(ot));
                    }
                }
            }
            if (!vt.empty())
                local_var_types_[std::string(node_text(nm))] = vt;
        }
        return;
    }

    if (node_type == "object_creation_expression") {
        add_constructor_call(node);
    } else if (node_type == "invocation_expression") {
        TSNode func = ts_node_child_by_field_name(node, "function",
                                                  static_cast<uint32_t>(8));
        if (ts_node_is_null(func)) return;
        if (std::string_view(ts_node_type(func)) == "member_access_expression") {
            TSNode nm = ts_node_child_by_field_name(func, "name",
                                                    static_cast<uint32_t>(4));
            TSNode ex = ts_node_child_by_field_name(func, "expression",
                                                    static_cast<uint32_t>(10));
            if (ts_node_is_null(nm)) return;
            Reference cref =
                create_call_reference(nm, node);
            std::string_view recv =
                ts_node_is_null(ex) ? std::string_view("this") : node_text(ex);
            add_qualified_call(std::move(cref), recv, node_text(nm));
        } else if (std::string_view(ts_node_type(func)) == "identifier") {
            add_qualified_call(create_call_reference(func, node), "this", node_text(func));
        }
    }
}

}  // namespace lci::parser
