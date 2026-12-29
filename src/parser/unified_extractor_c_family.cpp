#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves C and C++ only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

namespace {

// True when `node` sits inside a function DEFINITION (or lambda) body /
// signature rather than a bare prototype or field declaration. Prototype
// parameters must not become symbols: a header full of declarations would
// scatter Variable symbols through class scopes, where the class_variables
// getter would misread them as members.
bool inside_function_definition(TSNode node) {
    TSNode p = ts_node_parent(node);
    for (int depth = 0; depth < 24 && !ts_node_is_null(p); ++depth) {
        std::string_view t = ts_node_type(p);
        // A body reached from below: we are inside real function code.
        // (Locals sit in declaration -> compound_statement, so plain
        // "declaration" is NOT decisive on its own.)
        if (t == "compound_statement" || t == "function_definition" ||
            t == "lambda_expression") {
            return true;
        }
        // File / namespace / class level reached without crossing a body:
        // prototype parameter or global — not this extractor's business.
        if (t == "translation_unit" || t == "namespace_definition" ||
            t == "field_declaration_list") {
            return false;
        }
        p = ts_node_parent(p);
    }
    return false;
}

TSNode pick_cpp_reference_leaf(TSNode node) {
    if (ts_node_is_null(node)) return node;

    const char* raw_type = ts_node_type(node);
    std::string_view node_type(raw_type ? raw_type : "");

    if (node_type == "field_expression") {
        TSNode field = ts_node_child_by_field_name(
            node, "field", static_cast<uint32_t>(std::strlen("field")));
        if (!ts_node_is_null(field)) return field;
    }

    if (node_type == "qualified_identifier" || node_type == "scoped_identifier" ||
        node_type == "template_function" || node_type == "template_method") {
        for (const char* field_name : {"name", "field"}) {
            TSNode child = ts_node_child_by_field_name(
                node, field_name,
                static_cast<uint32_t>(std::strlen(field_name)));
            if (!ts_node_is_null(child)) return pick_cpp_reference_leaf(child);
        }
    }

    uint32_t child_count = ts_node_named_child_count(node);
    for (uint32_t i = child_count; i > 0; --i) {
        TSNode child = ts_node_named_child(node, i - 1);
        if (ts_node_is_null(child)) continue;
        std::string_view child_type(ts_node_type(child));
        if (child_type == "identifier" || child_type == "field_identifier" ||
            child_type == "type_identifier" ||
            child_type == "namespace_identifier" ||
            child_type == "destructor_name") {
            return child;
        }
    }

    return node;
}

/// The name of the function that `*Find(int)` declares, or the null node for
/// `(*done)(int)`, a variable that holds one.
TSNode declared_function_name(TSNode declarator) {
    while (!ts_node_is_null(declarator)) {
        const TSNode inner = inner_declarator(declarator);
        if (std::string_view(ts_node_type(declarator)) ==
            "function_declarator") {
            const bool pointer =
                !ts_node_is_null(inner) &&
                std::string_view(ts_node_type(inner)) ==
                    "parenthesized_declarator";
            return pointer ? TSNode{} : inner;
        }
        declarator = inner;
    }
    return TSNode{};
}

bool is_cpp_type_declaration_name_context(TSNode node) {
    TSNode parent = ts_node_parent(node);
    if (ts_node_is_null(parent)) return false;

    std::string_view parent_type(ts_node_type(parent));
    return parent_type == "class_specifier" || parent_type == "struct_specifier" ||
           parent_type == "enum_specifier" ||
           parent_type == "namespace_definition";
}

}  // namespace

// C-family `typedef ... Name;`. `typedef struct X {...} X;` yields BOTH
// X:struct (the specifier) and X:type (this alias); an anonymous
// `typedef struct {...} Anon, *AnonPtr;` yields Anon:type and AnonPtr:type.
void UnifiedExtractor::extract_c_typedef(TSNode node) {
    const uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        const char* of = ts_node_field_name_for_child(node, i);
        if (of == nullptr || std::string_view(of) != "declarator") continue;
        // The name of `typedef Edge* const* Edges;` and of
        // `typedef int (*Compare)(Edge*);` is below other declarators.
        TSNode name_node = ts_node_child(node, i);
        for (TSNode inner = name_node; !ts_node_is_null(inner);
             inner = inner_declarator(inner)) {
            name_node = inner;
        }
        const std::string_view type = get_node_type(name_node);
        if (!type.ends_with("identifier") && type != "primitive_type") continue;
        add_declaration(node, name_node, SymbolType::Type);
    }
}

void UnifiedExtractor::extract_cpp_fields(TSNode node) {
    const uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        const char* field = ts_node_field_name_for_child(node, i);
        if (field == nullptr || std::string_view(field) != "declarator") {
            continue;
        }
        // A method's declaration has no variable in its declarator.
        TSNode id = declarator_identifier(ts_node_child(node, i));
        add_declaration(id, id, SymbolType::Field);
    }
}

void UnifiedExtractor::extract_cpp_prototypes(TSNode node) {
    // `FRIEND_TEST(Suite, Case);` in a class is a macro, not a constructor.
    const bool typed = !ts_node_is_null(field(node, "type"));
    const uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        const char* of = ts_node_field_name_for_child(node, i);
        if (of == nullptr || std::string_view(of) != "declarator") continue;
        const TSNode name = declared_function_name(ts_node_child(node, i));
        if (ts_node_is_null(name)) continue;
        const bool constructor =
            !typed && node_text(name) == enclosing_class_name();
        if (!typed && !constructor && get_node_type(name) != "destructor_name")
            continue;
        // `Foo bar(x);` in a body is a variable more often than a prototype.
        if (inside_function_definition(node)) return;
        // `friend void f();` declares a function outside of the class.
        const bool member =
            !typed || get_node_type(node) == "field_declaration" ||
            (!enclosing_class_name().empty() &&
             get_node_type(ts_node_parent(node)) != "friend_declaration");
        add_prototype(node, name,
                      constructor ? SymbolType::Constructor
                      : member    ? SymbolType::Method
                                  : SymbolType::Function,
                      !ts_node_is_null(field(node, "default_value")));
    }
}

TSNode UnifiedExtractor::declarator_identifier(TSNode declarator) {
    TSNode n = declarator;
    for (int depth = 0; depth < 8 && !ts_node_is_null(n); ++depth) {
        std::string_view t = get_node_type(n);
        if (t == "identifier" || t == "field_identifier") return n;
        // A function_declarator here means a prototype/function, not a
        // variable. `void (*callback)(int)` is the exception: a pointer in
        // parentheses is a variable that holds a function.
        TSNode inner = ts_node_child_by_field_name(
            n, "declarator", static_cast<uint32_t>(std::strlen("declarator")));
        if (t == "function_declarator" &&
            (ts_node_is_null(inner) ||
             get_node_type(inner) != "parenthesized_declarator")) {
            return TSNode{};
        }
        if (ts_node_is_null(inner)) {
            // reference_declarator has no field in some grammar versions;
            // fall back to the first named child.
            if (t == "reference_declarator" || t == "pointer_declarator" ||
                t == "parenthesized_declarator") {
                if (ts_node_named_child_count(n) == 0) return TSNode{};
                inner = ts_node_named_child(n, 0);
            } else {
                return TSNode{};
            }
        }
        n = inner;
    }
    return TSNode{};
}

void UnifiedExtractor::extract_cpp_parameter(TSNode node) {
    if (!inside_function_definition(node)) return;
    TSNode decl = ts_node_child_by_field_name(
        node, "declarator", static_cast<uint32_t>(std::strlen("declarator")));
    if (ts_node_is_null(decl)) return;  // unnamed parameter
    TSNode id = declarator_identifier(decl);
    if (ts_node_is_null(id)) return;
    const Symbol* sym = add_declaration(id, id, SymbolType::Variable);
    if (sym == nullptr) return;

    // Parameter marker scope (context_lookup_variables trap 6d): a
    // Variable-type scope whose name equals the symbol's own name marks it
    // as a parameter. This was previously producer-less in the port, so
    // only same-line-as-function parameters classified; wrapped signatures
    // mis-bucketed parameters as locals.
    ScopeInfo scope;
    scope.type = ScopeType::Variable;
    scope.name = sym->name;
    scope.full_path = build_full_qualified_name(scope.name);
    scope.start_line = sym->line;
    scope.end_line = sym->line;
    scope.level = current_level_;
    scopes_.push_back(std::move(scope));
}

void UnifiedExtractor::extract_cpp_init_declarator(TSNode node) {
    if (!inside_function_definition(node)) return;
    TSNode decl = ts_node_child_by_field_name(
        node, "declarator", static_cast<uint32_t>(std::strlen("declarator")));
    if (ts_node_is_null(decl)) return;
    TSNode id = declarator_identifier(decl);
    add_declaration(id, id, SymbolType::Variable);
}

void UnifiedExtractor::extract_cpp_local_declaration(TSNode node) {
    // Uninitialized locals ("int x;", "Foo a, b;"). Initialized declarators
    // are init_declarator nodes and get their own visit; anything reaching
    // a function_declarator is a prototype and is skipped by
    // declarator_identifier.
    if (!inside_function_definition(node)) return;
    uint32_t n = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < n; ++i) {
        TSNode child = ts_node_named_child(node, i);
        std::string_view t = get_node_type(child);
        if (t == "init_declarator") continue;  // separate visit
        if (t != "identifier" && t != "pointer_declarator" &&
            t != "reference_declarator" && t != "array_declarator" &&
            t != "parenthesized_declarator") {
            continue;  // type nodes, qualifiers
        }
        TSNode id = declarator_identifier(child);
        add_declaration(id, id, SymbolType::Variable);
    }
}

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

void UnifiedExtractor::process_c_family_reference(
    TSNode node, std::string_view node_type) {
    // Local type env (SCIP base case): this -> enclosing class; `T x;` /
    // `T x = ...` declarations. C++ method calls already resolve by bare
    // name (pick_cpp_reference_leaf returns the field), so this only adds
    // the receiver-type qualification that disambiguates same-named methods.
    if (node_type == "function_definition") {
        local_var_types_.clear();
        std::string cls = enclosing_class_name();
        if (!cls.empty()) local_var_types_["this"] = cls;
    } else if (node_type == "declaration") {
        TSNode ty = ts_node_child_by_field_name(node, "type",
                                                static_cast<uint32_t>(4));
        TSNode dcl = ts_node_child_by_field_name(
            node, "declarator", static_cast<uint32_t>(10));
        if (!ts_node_is_null(ty) && !ts_node_is_null(dcl)) {
            std::string tn = go_bare_type(node_text(ty));
            // Peel wrapping declarators down to the identifier:
            // `A* a = new A()` is init_declarator > pointer_declarator >
            // identifier, `A** a` nests pointer_declarator, etc. The `*`/`&`
            // live on the declarator, not the type, so `tn` stays "A".
            while (!ts_node_is_null(dcl)) {
                std::string_view dt(ts_node_type(dcl));
                if (dt == "init_declarator" || dt == "pointer_declarator" ||
                    dt == "reference_declarator" ||
                    dt == "array_declarator") {
                    dcl = inner_declarator(dcl);
                } else {
                    break;
                }
            }
            if (!ts_node_is_null(dcl) && !tn.empty() &&
                std::string_view(ts_node_type(dcl)) == "identifier")
                local_var_types_[std::string(node_text(dcl))] = tn;
        }
    }

    if (node_type == "new_expression") {
        TSNode type = ts_node_child_by_field_name(
            node, "type", static_cast<uint32_t>(4));
        if (!ts_node_is_null(type)) {
            std::string owner = go_bare_type(node_text(type));
            Reference cref = create_call_reference(type, node);
            cref.referenced_name = owner + "." + owner;
            references_.push_back(std::move(cref));
        }
    } else if (node_type == "call_expression") {
        TSNode func = ts_node_child_by_field_name(
            node, "function",
            static_cast<uint32_t>(std::strlen("function")));
        if (!ts_node_is_null(func)) {
            Reference cref = create_call_reference(pick_cpp_reference_leaf(func), node);
            const char* ft = ts_node_type(func);
            if (ft && (std::string_view(ft) == "qualified_identifier" ||
                       std::string_view(ft) == "scoped_identifier")) {
                // `Widget::compute(...)`: type the call as
                // "Widget.compute" so it resolves to the method whose
                // owning type is Widget (same mechanism as typed local
                // receivers), and credit the TYPE itself with a
                // type-position usage — qualified static calls left the
                // class with zero incoming refs.
                TSNode scope = ts_node_child_by_field_name(
                    func, "scope", static_cast<uint32_t>(5));
                TSNode nm = ts_node_child_by_field_name(
                    func, "name", static_cast<uint32_t>(4));
                if (!ts_node_is_null(scope) && !ts_node_is_null(nm)) {
                    std::string scope_text = std::string(node_text(scope));
                    auto sep = scope_text.rfind("::");
                    std::string owner = sep == std::string::npos
                                            ? scope_text
                                            : scope_text.substr(sep + 2);
                    std::string_view nm_type(ts_node_type(nm));
                    if (!owner.empty() &&
                        nm_type != "qualified_identifier" &&
                        nm_type != "scoped_identifier") {
                        cref.referenced_name =
                            owner + "." + cref.referenced_name;
                        Reference tref = create_reference(
                            scope, ReferenceType::Usage,
                            RefStrength::Loose);
                        tref.referenced_name = owner;
                        tref.type_position = true;
                        references_.push_back(std::move(tref));
                    }
                }
            } else if (ft && std::string_view(ft) == "field_expression") {
                TSNode arg = ts_node_child_by_field_name(
                    func, "argument", static_cast<uint32_t>(8));
                TSNode fld = ts_node_child_by_field_name(
                    func, "field", static_cast<uint32_t>(5));
                if (!ts_node_is_null(arg) && !ts_node_is_null(fld)) {
                    auto recv = node_text(arg);
                    auto lv = local_var_types_.find(recv);
                    if (lv != local_var_types_.end() &&
                        !lv->second.empty()) {
                        cref.referenced_name =
                            lv->second + "." + std::string(node_text(fld));
                    } else if (!is_self_receiver(recv)) {
                        cref.foreign_receiver = true;
                    }
                }
            }
            references_.push_back(std::move(cref));
        }
    } else if ((node_type == "type_identifier" ||
                node_type == "qualified_identifier" ||
                node_type == "scoped_identifier") &&
               !is_cpp_type_declaration_name_context(node)) {
        TSNode leaf = pick_cpp_reference_leaf(node);
        Reference uref = create_reference(leaf, ReferenceType::Usage,
                                          RefStrength::Loose);
        // Keep the innermost scope qualifier on a nested-type use so
        // resolution can disambiguate: Outer::Inner -> "Outer.Inner"
        // matches the Inner whose scope_chain contains Outer, not a
        // same-named standalone type (ReferenceTracker::Snapshot vs a
        // minor Snapshot). Only the immediate scope is used; deeper
        // qualification (A::B::C) still resolves on the leaf.
        if (node_type == "qualified_identifier" ||
            node_type == "scoped_identifier") {
            TSNode scope = ts_node_child_by_field_name(
                node, "scope", static_cast<uint32_t>(std::strlen("scope")));
            if (!ts_node_is_null(scope)) {
                std::string_view sv = node_text(scope);
                // Bare last segment of the scope (ns::Outer -> Outer).
                if (auto cc = sv.rfind("::"); cc != std::string_view::npos)
                    sv = sv.substr(cc + 2);
                std::string_view leaf_name = node_text(leaf);
                if (!sv.empty() && !leaf_name.empty())
                    uref.referenced_name =
                        std::string(sv) + "." + std::string(leaf_name);
            }
        }
        // A bare type_identifier (declaration `Foo x;`, parameter type,
        // base specifier) is a TYPE position: resolution must consider
        // type symbols only, or a declared constructor makes the name
        // ambiguous and no edge is built (the C++ dead-export class).
        if (node_type == "type_identifier" ||
            std::string_view(ts_node_type(leaf)) == "type_identifier") {
            uref.type_position = true;
        }
        references_.push_back(std::move(uref));
    } else if (node_type == "identifier") {
        // Function-value use: a bare identifier naming a function passed
        // as a value — reg(handler), &handler, auto f = handler. Emit a
        // Usage ref so the function shows callers and is not judged dead.
        if (handled_nodes_.contains(reinterpret_cast<uintptr_t>(node.id)))
            return;
        std::string_view id = node_text(node);
        if (id.empty() || local_var_types_.contains(id))
            return;
        TSNode parent = ts_node_parent(node);
        if (ts_node_is_null(parent)) return;
        std::string_view pt = ts_node_type(parent);
        bool value_pos = pt == "argument_list" ||
                         pt == "init_declarator" ||
                         pt == "return_statement" ||
                         pt == "pointer_expression" ||   // &handler
                         pt == "unary_expression" ||
                         pt == "assignment_expression" ||
                         pt == "initializer_list";
        if (value_pos)
            references_.push_back(create_reference(
                node, ReferenceType::Usage, RefStrength::Loose));
    }
}

}  // namespace lci::parser
