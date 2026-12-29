#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves JavaScript and TypeScript only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

bool is_object_literal_function(TSNode func_node) {
    const TSNode parent = ts_node_parent(func_node);
    if (ts_node_is_null(parent)) return false;
    const std::string_view type = ts_node_type(parent);
    return type == "object" || type == "pair";
}

std::pair<TSNode, TSNode> UnifiedExtractor::naming_of_function_literal(
    TSNode func_node) {
    const TSNode parent = ts_node_parent(func_node);
    if (ts_node_is_null(parent)) return {};
    const std::string_view type = get_node_type(parent);
    if (type == "variable_declarator") return {parent, field(parent, "name")};
    if (type != "pair") return {};
    TSNode key = field(parent, "key");
    if (ts_node_is_null(key)) return {};
    // `'on-key': ...` is named on-key.
    if (get_node_type(key) == "string") {
        key = first_named_child_typed(key, "string_fragment");
        if (ts_node_is_null(key)) return {};
    } else if (get_node_type(key) != "property_identifier") {
        return {};  // computed, or a number
    }
    return {parent, key};
}

bool UnifiedExtractor::is_arrow_function_declarator(TSNode node) {
    TSNode value = ts_node_child_by_field_name(
        node, "value", static_cast<uint32_t>(std::strlen("value")));
    if (ts_node_is_null(value)) return false;
    std::string_view vt = get_node_type(value);
    return vt == "arrow_function" || vt == "function_expression" ||
           vt == "generator_function";
}

void UnifiedExtractor::extract_arrow_function_dual(TSNode func_node,
                                                   TSNode decl_node) {
    TSNode name_node = field(decl_node, "name");
    if (ts_node_is_null(name_node)) return;
    const std::string_view name = node_text(name_node);
    if (name.empty()) return;

    const TSPoint start = ts_node_start_point(decl_node);
    const TSPoint end = ts_node_end_point(func_node);
    add_block(name, BlockType::Function, start, end);
    add_symbol(name, SymbolType::Function, start, end).parameter_count =
        count_parameter_names(func_node);
    // The name is a variable as well.
    add_symbol(name, SymbolType::Variable, start, end);
}

void UnifiedExtractor::extract_object_function(TSNode func_node, TSNode pair) {
    const TSNode name_node = naming_of_function_literal(func_node).second;
    Symbol* sym = add_declaration(pair, name_node, SymbolType::Method,
                                  BlockType::Method);
    if (sym == nullptr) return;
    describe_callable(*sym, func_node);
    sym->in_object_literal = true;
    note_declaration(pair, std::string(node_text(field(pair, "key"))) + ": " +
                               extract_signature(func_node));
}

void UnifiedExtractor::extract_constructor(TSNode node) {
    const TSPoint start = declaration_start(node);
    const TSPoint end = ts_node_end_point(node);
    add_block("constructor", BlockType::Constructor, start, end);
    add_symbol("constructor", SymbolType::Constructor, start, end);
}

void UnifiedExtractor::extract_property(TSNode node) {
    TSNode name_node = field(node, "name");
    if (ts_node_is_null(name_node)) name_node = field(node, "property");
    add_declaration(node, name_node, SymbolType::Property);
}

void UnifiedExtractor::extract_js_import(TSNode node) {
    TSNode source = ts_node_child_by_field_name(
        node, "source", static_cast<uint32_t>(std::strlen("source")));
    if (ts_node_is_null(source)) return;

    std::string_view path = node_text(source);
    // Remove surrounding quotes
    if (path.size() >= 2 &&
        (path.front() == '"' || path.front() == '\'')) {
        path = path.substr(1, path.size() - 2);
    }
    add_import(path, node);
}

void UnifiedExtractor::process_js_reference(TSNode node,
                                            std::string_view node_type) {
    uintptr_t node_id = reinterpret_cast<uintptr_t>(node.id);
    auto is_handled = [&](TSNode n) {
        return handled_nodes_.contains(reinterpret_cast<uintptr_t>(n.id));
    };

    // Local type env (SCIP base case). this -> enclosing class; TS-annotated
    // params/vars (`x: T`, `(x: T)`) and `new T()` constructions.
    if (node_type == "method_definition" ||
        node_type == "function_declaration" ||
        node_type == "function_expression" || node_type == "arrow_function" ||
        node_type == "generator_function_declaration") {
        local_var_types_.clear();
        // `this` in `{ open() {} }` is the object, not the class around it.
        std::string cls = enclosing_class_name();
        if (!cls.empty() && (node_type == "arrow_function" ||
                             !is_object_literal_function(node)))
            local_var_types_["this"] = cls;
        TSNode params = ts_node_child_by_field_name(
            node, "parameters", static_cast<uint32_t>(10));
        if (!ts_node_is_null(params)) {
            uint32_t n = ts_node_named_child_count(params);
            for (uint32_t i = 0; i < n; ++i) {
                TSNode p = ts_node_named_child(params, i);
                TSNode ty = ts_node_child_by_field_name(
                    p, "type", static_cast<uint32_t>(4));
                TSNode pat = ts_node_child_by_field_name(
                    p, "pattern", static_cast<uint32_t>(7));
                if (!ts_node_is_null(ty) && !ts_node_is_null(pat)) {
                    const char* pt = ts_node_type(pat);
                    if (pt && std::string_view(pt) == "identifier") {
                        std::string tn = js_bare_type(node_text(ty));
                        if (!tn.empty())
                            local_var_types_[std::string(node_text(pat))] = tn;
                    }
                }
            }
        }
        // fall through (arrow/function bodies still get their refs walked)
    } else if (node_type == "variable_declarator") {
        TSNode nm = ts_node_child_by_field_name(node, "name",
                                                static_cast<uint32_t>(4));
        if (!ts_node_is_null(nm)) {
            const char* nt = ts_node_type(nm);
            if (nt && std::string_view(nt) == "identifier") {
                std::string ty;
                TSNode tann = ts_node_child_by_field_name(
                    node, "type", static_cast<uint32_t>(4));
                if (!ts_node_is_null(tann)) {
                    ty = js_bare_type(node_text(tann));
                } else {
                    TSNode val = ts_node_child_by_field_name(
                        node, "value", static_cast<uint32_t>(5));
                    if (!ts_node_is_null(val)) {
                        const char* vt = ts_node_type(val);
                        if (vt && std::string_view(vt) == "new_expression") {
                            TSNode ctor = ts_node_child_by_field_name(
                                val, "constructor", static_cast<uint32_t>(11));
                            if (!ts_node_is_null(ctor))
                                ty = js_bare_type(node_text(ctor));
                        }
                    }
                }
                if (!ty.empty())
                    local_var_types_[std::string(node_text(nm))] = ty;
            }
        }
    }

    if (node_type == "new_expression") {
        TSNode ctor = ts_node_child_by_field_name(
            node, "constructor", static_cast<uint32_t>(11));
        if (!ts_node_is_null(ctor)) {
            Reference cref = create_call_reference(ctor, node);
            cref.referenced_name =
                js_bare_type(node_text(ctor)) + ".constructor";
            references_.push_back(std::move(cref));
        }
    } else if (node_type == "call_expression") {
        TSNode func = ts_node_child_by_field_name(
            node, "function",
            static_cast<uint32_t>(std::strlen("function")));
        if (ts_node_is_null(func)) return;
        // Method call obj.M(...): tag the PROPERTY (method name) as the Call so
        // it resolves to the method symbol (not the un-resolvable "obj.M"); the
        // member_expression branch then skips it. Qualify "Type.M" when obj's
        // type is known (this -> class, typed local).
        const char* ftype = ts_node_type(func);
        if (ftype && std::string_view(ftype) == "member_expression") {
            TSNode prop = ts_node_child_by_field_name(
                func, "property", static_cast<uint32_t>(std::strlen("property")));
            if (!ts_node_is_null(prop)) {
                handled_nodes_.insert(reinterpret_cast<uintptr_t>(prop.id));
                Reference cref = create_call_reference(prop, node);
                TSNode obj = ts_node_child_by_field_name(
                    func, "object", static_cast<uint32_t>(6));
                if (!ts_node_is_null(obj)) {
                    auto recv = node_text(obj);
                    auto it = local_var_types_.find(recv);
                    if (it != local_var_types_.end() && !it->second.empty()) {
                        cref.referenced_name =
                            it->second + "." + std::string(node_text(prop));
                    } else if (is_declared_type_receiver(symbols_, recv)) {
                        cref.referenced_name = js_bare_type(recv) + "." +
                                               std::string(node_text(prop));
                    } else if (!is_self_receiver(recv)) {
                        // Array.isArray / observer.next: a call through an
                        // unknown non-self receiver is never direct recursion
                        // and must not be guessed (trpc's fake recursion=
                        // entries were exactly this shape).
                        cref.foreign_receiver = true;
                    }
                }
                references_.push_back(std::move(cref));
                return;
            }
        }
        handled_nodes_.insert(reinterpret_cast<uintptr_t>(func.id));
        Reference cref = create_call_reference(func, node);
        cref.never_member =
            std::string_view(ts_node_type(func)) == "identifier";
        references_.push_back(std::move(cref));
    } else if (node_type == "member_expression") {
        TSNode prop = ts_node_child_by_field_name(
            node, "property",
            static_cast<uint32_t>(std::strlen("property")));
        if (!ts_node_is_null(prop) && !is_handled(prop)) {
            handled_nodes_.insert(
                reinterpret_cast<uintptr_t>(prop.id));
            references_.push_back(
                create_reference(prop, ReferenceType::Usage, RefStrength::Loose));
        }
    } else if (node_type == "import_statement") {
        TSNode source = ts_node_child_by_field_name(
            node, "source", static_cast<uint32_t>(std::strlen("source")));
        if (!ts_node_is_null(source)) {
            references_.push_back(
                create_reference(source, ReferenceType::Import,
                                 RefStrength::Tight));
        }
    } else if (node_type == "identifier") {
        // Skip if already handled or in import context
        if (handled_nodes_.contains(node_id)) return;
        if (in_import_context_) return;
        references_.push_back(
            create_reference(node, ReferenceType::Usage, RefStrength::Loose));
    }
}

void UnifiedExtractor::process_js_type_relationships(
    TSNode node, std::string_view node_type) {
    if (node_type != "class_declaration" &&
        node_type != "abstract_class_declaration" &&
        node_type != "class_definition") {
        return;
    }

    // Look for extends clause
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        std::string_view ct = get_node_type(child);
        if (ct == "class_heritage") {
            // TypeScript: class_heritage contains extends_clause
            uint32_t hcount = ts_node_child_count(child);
            for (uint32_t j = 0; j < hcount; ++j) {
                TSNode hchild = ts_node_child(child, j);
                std::string_view ht = get_node_type(hchild);
                if (ht == "identifier" || ht == "member_expression") {
                    references_.push_back(create_reference(
                        hchild, ReferenceType::Extends, RefStrength::Tight));
                    continue;
                }
                if (ht == "extends_clause" || ht == "implements_clause") {
                    ReferenceType rt = (ht == "extends_clause")
                                           ? ReferenceType::Extends
                                           : ReferenceType::Implements;
                    // Extract type names from the clause
                    uint32_t ec = ts_node_child_count(hchild);
                    for (uint32_t k = 0; k < ec; ++k) {
                        TSNode type_node = ts_node_child(hchild, k);
                        std::string_view tt = get_node_type(type_node);
                        if (tt == "identifier" || tt == "type_identifier" ||
                            tt == "member_expression") {
                            references_.push_back(create_reference(
                                type_node, rt, RefStrength::Tight));
                        }
                    }
                }
            }
        }
        // Simple extends for JavaScript
        if (ct == "identifier" && i > 0) {
            TSNode prev = ts_node_child(node, i - 1);
            if (!ts_node_is_null(prev) && get_node_type(prev) == "extends") {
                references_.push_back(create_reference(
                    child, ReferenceType::Extends, RefStrength::Tight));
            }
        }
    }
}

}  // namespace lci::parser
