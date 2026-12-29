#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves Kotlin only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

void UnifiedExtractor::extract_kotlin_companion(TSNode node) {
    // tree-sitter-kotlin is fieldless; a named companion carries a
    // type_identifier, an anonymous one does not.
    TSNode name_node = first_named_child_typed(node, "type_identifier");
    const std::string_view name =
        ts_node_is_null(name_node) ? "Companion" : node_text(name_node);
    if (name.empty()) return;
    add_symbol(name, SymbolType::Companion, declaration_start(node),
               ts_node_end_point(node));
}

// Kotlin property_declaration: `[modifiers] val|var name[: Type] = init`.
// Scope decides the kind and whether it is a declaration at all:
//   - function/statements body -> local, NOT a top-level symbol
//   - class_body / companion body -> Property
//   - file level -> Constant (`const val`) or Variable
void UnifiedExtractor::extract_kotlin_property(TSNode node) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) {
        // Fieldless: the name lives in a variable_declaration child.
        TSNode var_decl = first_named_child_typed(node, "variable_declaration");
        if (!ts_node_is_null(var_decl)) {
            name_node = ts_node_child_by_field_name(
                var_decl, "name", static_cast<uint32_t>(std::strlen("name")));
            if (ts_node_is_null(name_node))
                name_node = first_named_child_typed(var_decl, "simple_identifier");
        }
    }
    if (ts_node_is_null(name_node)) return;

    // Scope decides the kind and whether the declaration is indexed at all.
    // Direct parent: class_body -> Property, source_file -> file level,
    // statements/function_body/control_structure_body -> function-local.
    TSNode parent = ts_node_parent(node);
    const std::string_view parent_type =
        ts_node_is_null(parent) ? std::string_view{} : get_node_type(parent);

    SymbolType kind = SymbolType::Variable;
    if (parent_type == "statements" || parent_type == "function_body" ||
        parent_type == "control_structure_body") {
        return;  // local declaration, not a top-level symbol
    } else if (parent_type == "class_body") {
        kind = SymbolType::Property;
    } else {
        // File level: `const val` is a Constant, `val`/`var` a Variable.
        const uint32_t count = ts_node_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            TSNode child = ts_node_child(node, i);
            if (get_node_type(child) != "modifiers") continue;
            const uint32_t mc = ts_node_named_child_count(child);
            for (uint32_t j = 0; j < mc; ++j) {
                TSNode mod = ts_node_named_child(child, j);
                if (get_node_type(mod) == "property_modifier" &&
                    node_text(mod) == "const") {
                    kind = SymbolType::Constant;
                }
            }
        }
    }

    add_declaration(node, name_node, kind);
}

void UnifiedExtractor::process_kotlin_reference(TSNode node,
                                                std::string_view node_type) {
    // Kotlin's grammar is largely fieldless; navigate by ordered children.
    if (node_type == "class_declaration") {
        // Fresh property env per class; harvest primary-constructor
        // parameters (`class Pump(private val engine: Engine)`) — they are
        // properties whose receivers must qualify inside every method.
        kotlin_property_types_.clear();
        uint32_t n = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode c = ts_node_named_child(node, i);
            if (std::string_view(ts_node_type(c)) != "primary_constructor")
                continue;
            uint32_t pc = ts_node_named_child_count(c);
            for (uint32_t k = 0; k < pc; ++k) {
                TSNode p = ts_node_named_child(c, k);
                if (std::string_view(ts_node_type(p)) != "class_parameter")
                    continue;
                std::string_view pname;
                std::string ptype;
                uint32_t pn = ts_node_named_child_count(p);
                for (uint32_t j = 0; j < pn; ++j) {
                    TSNode cc = ts_node_named_child(p, j);
                    std::string_view ct(ts_node_type(cc));
                    if (ct == "simple_identifier" && pname.empty())
                        pname = node_text(cc);
                    else if (ct == "user_type")
                        ptype = js_bare_type(node_text(cc));
                }
                if (!pname.empty() && !ptype.empty())
                    kotlin_property_types_[std::string(pname)] = ptype;
            }
        }
        return;
    }
    if (node_type == "function_declaration") {
        local_var_types_.clear();
        std::string cls = enclosing_class_name();
        if (!cls.empty()) local_var_types_["this"] = cls;
        return;
    }
    if (node_type == "property_declaration") {
        // `val a: A` or `val a = A()`. The variable_declaration child holds the
        // name (+ optional user_type); a call_expression sibling yields the
        // constructed type for `= A()`.
        TSNode vd{};
        uint32_t n = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode c = ts_node_named_child(node, i);
            if (std::string_view(ts_node_type(c)) == "variable_declaration") {
                vd = c;
                break;
            }
        }
        if (ts_node_is_null(vd)) return;
        std::string_view name;
        std::string type;
        uint32_t vc = ts_node_named_child_count(vd);
        for (uint32_t i = 0; i < vc; ++i) {
            TSNode c = ts_node_named_child(vd, i);
            std::string_view ct(ts_node_type(c));
            if (ct == "simple_identifier" && name.empty())
                name = node_text(c);
            else if (ct == "user_type")
                type = js_bare_type(node_text(c));
        }
        if (type.empty()) {
            for (uint32_t i = 0; i < n; ++i) {
                TSNode c = ts_node_named_child(node, i);
                if (std::string_view(ts_node_type(c)) == "call_expression") {
                    TSNode callee = ts_node_named_child(c, 0);
                    if (!ts_node_is_null(callee) &&
                        std::string_view(ts_node_type(callee)) ==
                            "simple_identifier")
                        type = std::string(node_text(callee));
                }
            }
        }
        if (!name.empty() && !type.empty()) {
            local_var_types_[std::string(name)] = type;
            // Class-body property: keep the type across the class's methods.
            kotlin_property_types_[std::string(name)] = type;
        }
        return;
    }

    if (node_type == "call_expression") {
        TSNode first = ts_node_named_child(node, 0);
        if (ts_node_is_null(first)) return;
        std::string_view ft(ts_node_type(first));
        if (ft == "navigation_expression") {
            // receiver . method  — first child is the receiver, then a
            // navigation_suffix whose simple_identifier is the method.
            TSNode recv = ts_node_named_child(first, 0);
            TSNode suffix{};
            uint32_t nc = ts_node_named_child_count(first);
            for (uint32_t i = 0; i < nc; ++i) {
                TSNode c = ts_node_named_child(first, i);
                if (std::string_view(ts_node_type(c)) == "navigation_suffix")
                    suffix = c;
            }
            if (ts_node_is_null(suffix)) return;
            TSNode m = ts_node_named_child(suffix, 0);
            if (ts_node_is_null(m)) return;
            Reference cref =
                create_call_reference(m, node);
            std::string_view rt =
                ts_node_is_null(recv) ? std::string_view() : node_text(recv);
            // Class-property receiver: the type survives across methods in
            // kotlin_property_types_ (local_var_types_ clears per function).
            if (!rt.empty() && !local_var_types_.contains(rt)) {
                auto pit = kotlin_property_types_.find(rt);
                if (pit != kotlin_property_types_.end() &&
                    !pit->second.empty()) {
                    cref.referenced_name =
                        pit->second + "." + std::string(node_text(m));
                    references_.push_back(std::move(cref));
                    return;
                }
            }
            if (is_declared_type_receiver(symbols_, rt)) {
                cref.referenced_name = js_bare_type(rt) + "." +
                                       std::string(node_text(m));
                references_.push_back(std::move(cref));
                return;
            }
            add_qualified_call(std::move(cref), rt, node_text(m));
        } else if (ft == "simple_identifier") {
            add_qualified_call(create_call_reference(first, node), "this", node_text(first));
        }
    }
}

}  // namespace lci::parser
