#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves PHP only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

void UnifiedExtractor::extract_php_property(TSNode node) {
    const TSPoint start = declaration_start(node);
    const TSPoint end = ts_node_end_point(node);
    const uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        if (get_node_type(child) != "property_element") continue;
        TSNode name_node = ts_node_child_by_field_name(
            child, "name", static_cast<uint32_t>(std::strlen("name")));
        if (ts_node_is_null(name_node)) continue;
        std::string_view name = node_text(name_node);
        if (!name.empty() && name.front() == '$') name.remove_prefix(1);
        if (name.empty()) continue;
        add_symbol(name, SymbolType::Property, start, end);
    }
}

void UnifiedExtractor::extract_php_const(TSNode node) {
    const TSPoint start = declaration_start(node);
    const TSPoint end = ts_node_end_point(node);
    // const_declaration may have name field or contain const_element children
    TSNode name_node = field(node, "name");
    if (!ts_node_is_null(name_node)) {
        add_symbol(node_text(name_node), SymbolType::Constant, start, end);
        return;
    }

    // Fallback: look for const_element children
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        if (get_node_type(child) != "const_element") continue;
        TSNode cname = field(child, "name");
        if (ts_node_is_null(cname))
            cname = first_named_child_typed(child, "name");
        if (ts_node_is_null(cname)) continue;
        add_symbol(node_text(cname), SymbolType::Constant, start, end);
    }
}

void UnifiedExtractor::process_php_reference(TSNode node,
                                             std::string_view node_type) {
    // $this -> enclosing class; `$x = new T()` locals (keys keep the `$`).
    if (node_type == "method_declaration" ||
        node_type == "function_definition") {
        local_var_types_.clear();
        std::string cls = enclosing_class_name();
        if (!cls.empty()) local_var_types_["$this"] = cls;
        return;
    }
    if (node_type == "assignment_expression") {
        TSNode lhs = ts_node_child_by_field_name(node, "left",
                                                 static_cast<uint32_t>(4));
        TSNode rhs = ts_node_child_by_field_name(node, "right",
                                                 static_cast<uint32_t>(5));
        if (!ts_node_is_null(lhs) && !ts_node_is_null(rhs) &&
            std::string_view(ts_node_type(lhs)) == "variable_name" &&
            std::string_view(ts_node_type(rhs)) == "object_creation_expression") {
            // `new T(...)`: the first `name`/`qualified_name` child is the type.
            uint32_t n = ts_node_named_child_count(rhs);
            for (uint32_t i = 0; i < n; ++i) {
                TSNode c = ts_node_named_child(rhs, i);
                std::string_view ct(ts_node_type(c));
                if (ct == "name" || ct == "qualified_name") {
                    local_var_types_[std::string(node_text(lhs))] =
                        go_bare_type(node_text(c));
                    break;
                }
            }
        }
        return;
    }

    if (node_type == "object_creation_expression") {
        uint32_t n = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode type = ts_node_named_child(node, i);
            std::string_view tt(ts_node_type(type));
            if (tt != "name" && tt != "qualified_name") continue;
            Reference cref = create_call_reference(type, node);
            cref.referenced_name = go_bare_type(node_text(type)) +
                                   ".__construct";
            references_.push_back(std::move(cref));
            break;
        }
    } else if (node_type == "member_call_expression" ||
        node_type == "nullsafe_member_call_expression") {
        TSNode obj = ts_node_child_by_field_name(node, "object",
                                                 static_cast<uint32_t>(6));
        TSNode nm = ts_node_child_by_field_name(node, "name",
                                                static_cast<uint32_t>(4));
        if (ts_node_is_null(nm)) return;
        Reference cref =
            create_call_reference(nm, node);
        std::string_view recv =
            ts_node_is_null(obj) ? std::string_view() : node_text(obj);
        add_qualified_call(std::move(cref), recv, node_text(nm));
    } else if (node_type == "scoped_call_expression") {
        // `self::m()` / `static::m()` / `ClassName::m()` / `parent::m()`.
        // These previously emitted NO call reference at all, so PHP static
        // recursion never formed an edge (2026-08-26 re-panel finding).
        TSNode scope = ts_node_child_by_field_name(node, "scope",
                                                   static_cast<uint32_t>(5));
        TSNode nm = ts_node_child_by_field_name(node, "name",
                                               static_cast<uint32_t>(4));
        if (ts_node_is_null(nm)) return;
        Reference cref =
            create_call_reference(nm, node);
        std::string_view sc =
            ts_node_is_null(scope) ? std::string_view() : node_text(scope);
        if (sc == "self" || sc == "static") {
            // The current class: qualify when known so same-named methods on
            // other classes cannot capture the edge; recursion stays linkable.
            std::string cls = enclosing_class_name();
            if (!cls.empty())
                cref.referenced_name = cls + "." + std::string(node_text(nm));
        } else if (sc == "parent") {
            // A different class of unknown identity here: never direct
            // recursion, and not a bare-name guess either.
            cref.foreign_receiver = true;
        } else if (!sc.empty()) {
            // Explicit class: receiver-type-qualified; the resolver degrades
            // to the bare name when the type is not indexed. A class other
            // than the enclosing one is a foreign receiver — without the
            // flag, Psr7\Utils::modifyRequest inside
            // RedirectMiddleware::modifyRequest fell back to a bare-name
            // self-match and reported fake recursion.
            std::string cls = go_bare_type(sc);
            cref.referenced_name = cls + "." + std::string(node_text(nm));
            if (cls != enclosing_class_name()) cref.foreign_receiver = true;
        }
        references_.push_back(std::move(cref));
    } else if (node_type == "function_call_expression") {
        TSNode func = ts_node_child_by_field_name(node, "function",
                                                  static_cast<uint32_t>(8));
        if (!ts_node_is_null(func) &&
            std::string_view(ts_node_type(func)) == "name") {
            references_.push_back(
                create_call_reference(func, node));
        }
    }
}

void UnifiedExtractor::process_php_type_relationships(
    TSNode node, std::string_view node_type) {
    if (node_type != "class_declaration") return;
    TSNode body = ts_node_child_by_field_name(
        node, "body", static_cast<uint32_t>(std::strlen("body")));

    auto emit = [&](TSNode name_node, ReferenceType rt) {
        if (ts_node_is_null(name_node)) return;
        Reference ref = create_reference(name_node, rt, RefStrength::Tight);
        // Bare last segment of a namespaced name (App\Helper -> Helper).
        std::string_view nm = node_text(name_node);
        if (auto bs = nm.rfind('\\'); bs != std::string_view::npos)
            nm = nm.substr(bs + 1);
        ref.referenced_name = std::string(nm);
        references_.push_back(std::move(ref));
    };

    // extends BaseClass, implements Interface(s) — direct children.
    uint32_t n = ts_node_child_count(node);
    for (uint32_t i = 0; i < n; ++i) {
        TSNode c = ts_node_child(node, i);
        std::string_view ct = get_node_type(c);
        ReferenceType rt = ct == "base_clause"        ? ReferenceType::Extends
                           : ct == "class_interface_clause"
                               ? ReferenceType::Implements
                               : ReferenceType::Usage;
        if (ct != "base_clause" && ct != "class_interface_clause") continue;
        uint32_t cn = ts_node_named_child_count(c);
        for (uint32_t j = 0; j < cn; ++j) {
            TSNode nm = ts_node_named_child(c, j);
            std::string_view nt = get_node_type(nm);
            if (nt == "name" || nt == "qualified_name") emit(nm, rt);
        }
    }

    // use TraitName; inside the body — traits are compile-time flattened, so
    // the class GAINS the trait's methods: model as Extends so receiver-type
    // resolution follows the trait ($this->traitMethod resolves through it).
    if (!ts_node_is_null(body)) {
        uint32_t bn = ts_node_named_child_count(body);
        for (uint32_t i = 0; i < bn; ++i) {
            TSNode c = ts_node_named_child(body, i);
            if (get_node_type(c) != "use_declaration") continue;
            uint32_t un = ts_node_named_child_count(c);
            for (uint32_t j = 0; j < un; ++j) {
                TSNode nm = ts_node_named_child(c, j);
                std::string_view nt = get_node_type(nm);
                if (nt == "name" || nt == "qualified_name")
                    emit(nm, ReferenceType::Extends);
            }
        }
    }
}

}  // namespace lci::parser
