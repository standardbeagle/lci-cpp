#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves Rust only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

// Rust inline test scaffolding: an item under a `mod tests` ancestor, or
// carrying (or under a mod carrying) a #[cfg(test)] attribute. Preceding
// attribute_item siblings hold the attributes in tree-sitter-rust.
bool UnifiedExtractor::is_rust_test_scaffold(TSNode node) {
    auto has_cfg_test_attr = [&](TSNode item) {
        for (TSNode sib = ts_node_prev_named_sibling(item);
             !ts_node_is_null(sib);
             sib = ts_node_prev_named_sibling(sib)) {
            std::string_view st = get_node_type(sib);
            if (st != "attribute_item") break;
            if (node_text(sib).find("cfg(test") != std::string_view::npos)
                return true;
        }
        return false;
    };
    if (has_cfg_test_attr(node)) return true;
    for (TSNode p = ts_node_parent(node); !ts_node_is_null(p);
         p = ts_node_parent(p)) {
        if (get_node_type(p) != "mod_item") continue;
        TSNode nm =
            ts_node_child_by_field_name(p, "name", static_cast<uint32_t>(4));
        if (!ts_node_is_null(nm) && node_text(nm) == "tests") return true;
        if (has_cfg_test_attr(p)) return true;
    }
    return false;
}

void UnifiedExtractor::extract_rust_method(TSNode node) {
    Symbol* sym = extract_method(node);
    // Rust trait method declarations (`fn method(&self);`) carry no body.
    if (sym != nullptr && get_node_type(node) == "function_signature_item") {
        sym->declaration_only = true;
        sym->abstract_method = true;
    }
}

void UnifiedExtractor::extract_impl(TSNode node) {
    std::string_view name;
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        std::string_view ct = get_node_type(child);
        if (ct == "type_identifier" || ct == "generic_type") {
            name = node_text(child);
            break;
        }
    }
    if (name.empty()) name = "impl";

    const TSPoint start = declaration_start(node);
    const TSPoint end = ts_node_end_point(node);
    add_block(name, BlockType::Impl, start, end);
    add_symbol(name, SymbolType::Impl, start, end);
}

void UnifiedExtractor::process_rust_reference(TSNode node,
                                              std::string_view node_type) {
    // self -> impl type (the enclosing impl_item opens a Class scope named
    // after its type); typed params; `let x: T` / `let x = T::new()`.
    if (node_type == "function_item") {
        local_var_types_.clear();
        std::string cls = enclosing_class_name();
        if (!cls.empty()) local_var_types_["self"] = cls;
        TSNode params = ts_node_child_by_field_name(
            node, "parameters", static_cast<uint32_t>(10));
        if (!ts_node_is_null(params)) {
            uint32_t n = ts_node_named_child_count(params);
            for (uint32_t i = 0; i < n; ++i) {
                TSNode p = ts_node_named_child(params, i);
                if (std::string_view(ts_node_type(p)) != "parameter") continue;
                TSNode pat = ts_node_child_by_field_name(
                    p, "pattern", static_cast<uint32_t>(7));
                TSNode ty = ts_node_child_by_field_name(
                    p, "type", static_cast<uint32_t>(4));
                if (!ts_node_is_null(pat) && !ts_node_is_null(ty)) {
                    std::string tn = go_bare_type(node_text(ty));
                    if (!tn.empty())
                        local_var_types_[std::string(node_text(pat))] = tn;
                }
            }
        }
        return;
    }
    if (node_type == "let_declaration") {
        TSNode pat = ts_node_child_by_field_name(node, "pattern",
                                                 static_cast<uint32_t>(7));
        if (ts_node_is_null(pat) ||
            std::string_view(ts_node_type(pat)) != "identifier")
            return;
        std::string tn;
        TSNode ty = ts_node_child_by_field_name(node, "type",
                                                static_cast<uint32_t>(4));
        if (!ts_node_is_null(ty)) {
            tn = go_bare_type(node_text(ty));
        } else {
            TSNode val = ts_node_child_by_field_name(node, "value",
                                                     static_cast<uint32_t>(5));
            if (!ts_node_is_null(val)) {
                std::string_view vt(ts_node_type(val));
                if (vt == "struct_expression") {
                    TSNode n = ts_node_named_child(val, 0);
                    if (!ts_node_is_null(n)) tn = go_bare_type(node_text(n));
                } else if (vt == "call_expression") {
                    // `T::new(...)` / `T::default()` — type is the path prefix.
                    TSNode f = ts_node_child_by_field_name(
                        val, "function", static_cast<uint32_t>(8));
                    if (!ts_node_is_null(f) &&
                        std::string_view(ts_node_type(f)) == "scoped_identifier") {
                        TSNode path = ts_node_child_by_field_name(
                            f, "path", static_cast<uint32_t>(4));
                        if (!ts_node_is_null(path))
                            tn = go_bare_type(node_text(path));
                    }
                } else if (vt == "identifier") {
                    // unit struct: `let a = A;`
                    tn = go_bare_type(node_text(val));
                }
            }
        }
        if (!tn.empty())
            local_var_types_[std::string(node_text(pat))] = tn;
        return;
    }

    if (node_type == "call_expression") {
        TSNode func = ts_node_child_by_field_name(node, "function",
                                                  static_cast<uint32_t>(8));
        if (ts_node_is_null(func)) return;
        if (std::string_view(ts_node_type(func)) == "field_expression") {
            TSNode fld = ts_node_child_by_field_name(func, "field",
                                                     static_cast<uint32_t>(5));
            TSNode val = ts_node_child_by_field_name(func, "value",
                                                     static_cast<uint32_t>(5));
            if (ts_node_is_null(fld)) return;
            Reference cref =
                create_call_reference(fld, node);
            std::string_view recv =
                ts_node_is_null(val) ? std::string_view() : node_text(val);
            add_qualified_call(std::move(cref), recv, node_text(fld));
        } else if (std::string_view(ts_node_type(func)) == "identifier") {
            references_.push_back(
                create_call_reference(func, node));
        }
    }
}

}  // namespace lci::parser
