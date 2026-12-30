#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "unified_extractor_internal.h"

namespace lci::parser {

namespace {

/// True when a C/C++ class/struct/enum specifier carries a body — i.e. it
/// is a DEFINITION. Bodyless specifiers are forward declarations or type
/// usage (`struct Foo x;`) and must not create symbols.
bool cpp_specifier_has_body(TSNode node) {
    TSNode body = ts_node_child_by_field_name(
        node, "body", static_cast<uint32_t>(4));
    return !ts_node_is_null(body);
}

// True when a function_definition node is directly in a class body and is
// therefore a METHOD, not a free Function. Python: a block under a
// class_definition (climbing through decorated_definition wrappers). C/C++:
// a field_declaration_list (the class/struct/union specifier body). The old
// in_class_body_ flag spanned the whole class subtree, so a Python def
// nested inside a method read as Method and a C++ in-class
// function_definition (class_specifier was never flagged) read as Function.
bool function_definition_is_method(TSNode node) {
    TSNode p = ts_node_parent(node);
    while (!ts_node_is_null(p) &&
           std::string_view(ts_node_type(p)) == "decorated_definition") {
        p = ts_node_parent(p);
    }
    if (ts_node_is_null(p)) return false;
    std::string_view pt(ts_node_type(p));
    if (pt == "block") {
        TSNode gp = ts_node_parent(p);
        return !ts_node_is_null(gp) &&
               std::string_view(ts_node_type(gp)) == "class_definition";
    }
    return pt == "field_declaration_list";
}

}  // namespace

Symbol& UnifiedExtractor::add_symbol(std::string_view name, SymbolType type,
                                     TSPoint start, TSPoint end) {
    Symbol& sym = symbols_.emplace_back();
    sym.name = std::string(name);
    sym.type = type;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    return sym;
}

void UnifiedExtractor::add_block(std::string_view name, BlockType type,
                                 TSPoint start, TSPoint end) {
    BlockBoundary& block = blocks_.emplace_back();
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = type;
    block.name = std::string(name);
}

void UnifiedExtractor::add_import(std::string_view path, TSNode node) {
    Import& imp = imports_.emplace_back();
    imp.path = std::string(path);
    imp.file_id = file_id_;
    imp.line = line_of(node);
}

Symbol* UnifiedExtractor::add_declaration(TSNode node, TSNode name_node,
                                          SymbolType type,
                                          std::optional<BlockType> block) {
    if (ts_node_is_null(name_node)) return nullptr;
    const std::string_view name = node_text(name_node);
    if (name.empty()) return nullptr;
    const TSPoint start = declaration_start(node);
    const TSPoint end = ts_node_end_point(node);
    if (block) add_block(name, *block, start, end);
    return &add_symbol(name, type, start, end);
}

void UnifiedExtractor::process_symbol_node(TSNode node,
                                           std::string_view node_type) {
    // === FUNCTIONS ===
    if (node_type == "function_declaration" ||
        node_type == "generator_function_declaration" ||
        node_type == "func_literal") {
        extract_function(node, node_type);

    } else if (node_type == "function_definition") {
        if (function_definition_is_method(node)) {
            extract_function_definition_method(node);
        } else {
            extract_function(node, node_type);
        }

    } else if (node_type == "function_item") {
        if (in_trait_or_impl_body_) {
            extract_rust_method(node);
        } else {
            extract_function(node, node_type);
        }

    } else if (node_type == "function_signature_item") {
        // Rust trait method SIGNATURE (no body): a declaration-only Method.
        if (lang_ == LangId::Rust) extract_rust_method(node);

    } else if (node_type == "function_signature") {
        // TypeScript: an overload, or a function of `declare module`.
        add_prototype(node, field(node, "name"), SymbolType::Function, false);

    } else if (node_type == "method_signature" ||
               node_type == "abstract_method_signature") {
        // An interface has the same node: its members are no symbols.
        const TSNode parent = ts_node_parent(node);
        if (!ts_node_is_null(parent) &&
            get_node_type(parent) == "class_body") {
            add_prototype(node, field(node, "name"), SymbolType::Method,
                          node_type == "abstract_method_signature");
        }

    } else if (node_type == "macro_definition" && lang_ == LangId::Rust) {
        // macro_rules! name { ... } — the closest existing kind is Function;
        // no Macro variant exists in SymbolType.
        add_declaration(node, field(node, "name"), SymbolType::Function);

    } else if (node_type == "method_definition" ||
               node_type == "method_declaration" ||
               node_type == "method" || node_type == "singleton_method") {
        Symbol* sym = extract_method(node);
        if (sym != nullptr && is_js_ts()) {
            sym->in_object_literal = is_object_literal_function(node);
        }

    } else if (node_type == "arrow_function" ||
               node_type == "function_expression" ||
               node_type == "generator_function") {
        const TSNode naming = naming_of_function_literal(node).first;
        if (!ts_node_is_null(naming)) {
            if (get_node_type(naming) == "pair") {
                extract_object_function(node, naming);
            } else {
                extract_arrow_function_dual(node, naming);
            }
        }

    // === CLASSES ===
    } else if (node_type == "class_declaration" ||
               node_type == "abstract_class_declaration" ||
               node_type == "class_definition" ||
               node_type == "class_specifier" ||
               node_type == "class") {
        // C/C++ specifiers without a body are forward declarations (or
        // `struct Foo x;` usage sites), not definitions: they produced one
        // phantom Class symbol PER forward declaration (7 for
        // SideEffectAnalyzer alone), polluting `def`, making type-position
        // resolution ambiguous, and flooding dead-export candidates.
        if (node_type == "class_specifier" && !cpp_specifier_has_body(node))
            return;
        extract_class(node);

    // === INTERFACES ===
    } else if (node_type == "interface_declaration") {
        add_declaration(node, field(node, "name"), SymbolType::Interface,
                        BlockType::Interface);

    // === TYPES ===
    } else if (node_type == "type_declaration") {
        extract_type_declaration(node);

    } else if (node_type == "type_item" && lang_ == LangId::Rust) {
        add_declaration(node, field(node, "name"), SymbolType::Type);

    } else if (node_type == "type_definition") {
        // C-family `typedef ... Name;`. The alias name was never a symbol:
        // `typedef struct X {...} X;` surfaced only X:struct.
        if (is_c_family()) extract_c_typedef(node);

    } else if (node_type == "type_alias_declaration" ||
               node_type == "type_alias" ||
               node_type == "alias_declaration") {
        extract_type_alias(node);

    // === RUST CONST/STATIC ===
    } else if (node_type == "const_item" && lang_ == LangId::Rust) {
        add_declaration(node, field(node, "name"), SymbolType::Constant);

    } else if (node_type == "static_item" && lang_ == LangId::Rust) {
        add_declaration(node, field(node, "name"), SymbolType::Variable);

    // === STRUCTS ===
    } else if (node_type == "struct_item" ||
               node_type == "struct_declaration") {
        add_declaration(node, field(node, "name"), SymbolType::Struct,
                        BlockType::Struct);

    } else if (node_type == "union_item" && lang_ == LangId::Rust) {
        add_declaration(node, field(node, "name"), SymbolType::Struct,
                        BlockType::Struct);

    } else if (node_type == "struct_specifier") {
        if (!cpp_specifier_has_body(node)) return;  // fwd decl / usage
        add_declaration(node, field(node, "name"), SymbolType::Struct,
                        BlockType::Struct);

    // === ENUMS ===
    } else if (node_type == "enum_declaration" ||
               node_type == "enum_item") {
        add_declaration(node, field(node, "name"), SymbolType::Enum,
                        BlockType::Enum);

    } else if (node_type == "enum_specifier") {
        if (!cpp_specifier_has_body(node)) return;  // fwd decl / usage
        add_declaration(node, field(node, "name"), SymbolType::Enum,
                        BlockType::Enum);

    } else if (node_type == "enum_member_declaration" ||  // C#
               node_type == "enum_constant" ||            // Java
               node_type == "enum_variant" ||             // Rust
               node_type == "enumerator" ||               // C, C++
               node_type == "enum_case" ||                // PHP
               node_type == "enum_assignment") {          // TypeScript
        const TSNode name = field(node, "name");
        add_declaration(name, name, SymbolType::EnumMember);

    } else if (node_type == "enum_entry") {  // Kotlin
        const uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            TSNode child = ts_node_named_child(node, i);
            const std::string_view type = get_node_type(child);
            if (type == "simple_identifier" || type == "identifier") {
                add_declaration(child, child, SymbolType::EnumMember);
                break;
            }
        }

    } else if (node_type == "enum_body" &&
               family_ == LangFamily::kJsTs) {
        // `enum State { Ready, Done }`: a member without a value has no node
        // of its own around the name.
        const uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            TSNode child = ts_node_named_child(node, i);
            if (get_node_type(child) == "property_identifier") {
                add_declaration(child, child, SymbolType::EnumMember);
            }
        }

    // === RECORDS (C#, Java) ===
    } else if (node_type == "record_declaration") {
        add_declaration(node, field(node, "name"), SymbolType::Record,
                        BlockType::Class);

    // === TRAITS/IMPLS (Rust) ===
    } else if (node_type == "trait_item") {
        add_declaration(node, field(node, "name"), SymbolType::Trait,
                        BlockType::Trait);

    // === TRAITS (PHP) ===
    } else if (node_type == "trait_declaration") {
        add_declaration(node, field(node, "name"), SymbolType::Trait,
                        BlockType::Trait);

    } else if (node_type == "impl_item") {
        extract_impl(node);

    // === MODULES/NAMESPACES ===
    } else if (node_type == "module" || node_type == "mod_item") {
        add_declaration(node, field(node, "name"), SymbolType::Module,
                        BlockType::Module);

    } else if (node_type == "namespace_declaration" ||
               node_type == "file_scoped_namespace_declaration" ||
               node_type == "namespace_definition") {
        add_declaration(node, field(node, "name"), SymbolType::Namespace,
                        BlockType::Namespace);

    // === OBJECTS (Kotlin) ===
    } else if (node_type == "object_declaration") {
        // tree-sitter-kotlin is fieldless: the name is a type_identifier child.
        add_declaration(node, first_named_child_typed(node, "type_identifier"),
                        SymbolType::Object, BlockType::Class);

    } else if (node_type == "companion_object" && lang_ == LangId::Kotlin) {
        extract_kotlin_companion(node);

    // === ANNOTATION TYPES (Java) ===
    } else if (node_type == "annotation_type_declaration") {
        add_declaration(node, field(node, "name"), SymbolType::Annotation,
                        BlockType::Interface);

    // === DELEGATES (C#) ===
    } else if (node_type == "delegate_declaration") {
        add_declaration(node, field(node, "name"), SymbolType::Delegate);

    // === EVENTS (C#) ===
    } else if (node_type == "event_field_declaration") {
        extract_event(node);

    // === VARIABLES ===
    } else if (node_type == "variable_declarator") {
        TSNode parent = ts_node_parent(node);
        TSNode grandparent = ts_node_is_null(parent) ? TSNode{}
                                                    : ts_node_parent(parent);
        const std::string_view parent_type =
            ts_node_is_null(parent) ? std::string_view{} : get_node_type(parent);
        const std::string_view grandparent_type =
            ts_node_is_null(grandparent) ? std::string_view{}
                                         : get_node_type(grandparent);
        const bool owned_by_field =
            parent_type == "field_declaration" ||
            grandparent_type == "field_declaration" ||
            parent_type == "event_field_declaration" ||
            grandparent_type == "event_field_declaration";
        if (!owned_by_field && !is_arrow_function_declarator(node)) {
            extract_variable(node);
        }

    } else if (node_type == "for_in_statement") {
        // `for (const [key, value] of pairs)` declares key and value;
        // without const, let or var it assigns to names declared before.
        TSNode kind = ts_node_child_by_field_name(
            node, "kind", static_cast<uint32_t>(std::strlen("kind")));
        TSNode left = ts_node_child_by_field_name(
            node, "left", static_cast<uint32_t>(std::strlen("left")));
        if (!ts_node_is_null(kind) && !ts_node_is_null(left)) {
            extract_pattern_variables(left);
        }

    } else if (node_type == "assignment") {
        // Python module/class-body assignments are data declarations; Ruby
        // `CONST = value` is a Constant. Function-local assignments are not
        // top-level symbols in either language.
        if (lang_ == LangId::Python) {
            extract_python_assignment(node);
        } else if (lang_ == LangId::Ruby) {
            extract_ruby_constant(node);
        }

    } else if (node_type == "call" && lang_ == LangId::Ruby) {
        // `attr_accessor :a, :b` declares reader/writer methods with no body.
        extract_ruby_attr_accessor(node);

    } else if (node_type == "short_var_declaration" ||
               node_type == "var_declaration") {
        extract_go_variable(node, node_type);

    // === C/C++ LOCALS + PARAMETERS ===
    } else if (node_type == "parameter_declaration" ||
               node_type == "optional_parameter_declaration") {
        if (is_c_family()) extract_cpp_parameter(node);

    } else if (node_type == "init_declarator") {
        if (is_c_family()) extract_cpp_init_declarator(node);

    } else if (node_type == "declaration") {
        if (is_c_family()) {
            extract_cpp_local_declaration(node);
            extract_cpp_prototypes(node);
        }

    } else if (node_type == "const_declaration") {
        if (lang_ == LangId::Go) {
            extract_go_variable(node, node_type);
        } else if (lang_ == LangId::PHP) {
            extract_php_const(node);
        }

    // === ZIG STRUCTS ===
    } else if (node_type == "variable_declaration" &&
               lang_ == LangId::Zig) {
        extract_zig_import(node);
        extract_zig_struct(node);

    // === IMPORTS ===
    } else if (node_type == "import_statement") {
        if (lang_ == LangId::Python) {
            add_import(node_text(node), node);
        } else {
            extract_js_import(node);
        }

    } else if (node_type == "import_from_statement" ||      // Python
               node_type == "package_declaration" ||        // Java
               node_type == "using_declaration" ||          // C++
               node_type == "use_declaration" ||            // Rust
               node_type == "namespace_use_declaration") {  // PHP
        add_import(node_text(node), node);

    } else if (node_type == "import_spec") {
        extract_go_import(node);

    } else if (node_type == "import_declaration") {
        if (lang_ == LangId::Java || lang_ == LangId::Kotlin)
            add_import(node_text(node), node);

    } else if (node_type == "import_header" && lang_ == LangId::Kotlin) {
        add_import(node_text(node), node);

    // === C/C++ IMPORTS ===
    } else if (node_type == "preproc_include") {
        extract_preproc_include(node);

    // === C# IMPORTS ===
    } else if (node_type == "using_directive") {
        extract_using_directive(node);

    // === CONSTRUCTORS ===
    } else if (node_type == "constructor_definition") {
        extract_constructor(node);

    } else if (node_type == "constructor_declaration") {
        extract_constructor_declaration(node);

    // === PROPERTIES/FIELDS ===
    } else if (node_type == "property_definition" ||
               node_type == "public_field_definition" ||
               node_type == "field_definition") {
        extract_property(node);

    } else if (node_type == "property_declaration") {
        if (lang_ == LangId::CSharp) {
            add_declaration(node, field(node, "name"), SymbolType::Property);
        } else if (lang_ == LangId::PHP) {
            extract_php_property(node);
        } else if (lang_ == LangId::Kotlin) {
            extract_kotlin_property(node);
        }

    } else if (node_type == "field_declaration") {
        if (lang_ == LangId::CSharp) {
            extract_csharp_field(node);
        } else if (is_c_family()) {
            extract_cpp_fields(node);
            extract_cpp_prototypes(node);
        } else if (lang_ == LangId::Go &&
                   ts_node_is_null(ts_node_child_by_field_name(
                       node, "name",
                       static_cast<uint32_t>(std::strlen("name"))))) {
            extract_go_embedded_field(node);
        } else {
            extract_field(node);
        }
    }
}

uint8_t UnifiedExtractor::count_parameter_names(TSNode node) {
    // The "parameters" field name is shared by the Go / JS / TS / Python /
    // Java / C# / PHP / Rust / Kotlin function-and-method grammars (same
    // contract register_function_signature relies on); C++ nests it behind
    // the function_definition -> (nested) declarator chain.
    TSNode params = field(node, "parameters");
    if (ts_node_is_null(params)) {
        TSNode decl = field(node, "declarator");
        while (!ts_node_is_null(decl)) {
            params = field(decl, "parameters");
            if (!ts_node_is_null(params)) break;
            decl = inner_declarator(decl);
        }
    }
    if (ts_node_is_null(params)) {
        // Kotlin and Zig grammars are fieldless: their parameter containers
        // are named children rather than a `parameters` field. Without this
        // fallback arity-preferring resolution sees every callable as arity 0.
        uint32_t n = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode c = ts_node_named_child(node, i);
            std::string_view type = get_node_type(c);
            if (type == "function_value_parameters" || type == "parameters") {
                params = c;
                break;
            }
        }
    }
    if (ts_node_is_null(params)) return 0;

    // One parameter node may declare several names (Go's `a, b int`), so
    // count `name`-field children per parameter when the grammar provides
    // them and fall back to one name per non-comment parameter node.
    int count = 0;
    uint32_t n = ts_node_named_child_count(params);
    for (uint32_t i = 0; i < n; ++i) {
        TSNode p = ts_node_named_child(params, i);
        if (get_node_type(p) == "comment") continue;
        int names = 0;
        TSTreeCursor cursor = ts_tree_cursor_new(p);
        if (ts_tree_cursor_goto_first_child(&cursor)) {
            do {
                const char* f = ts_tree_cursor_current_field_name(&cursor);
                if (f != nullptr && std::strcmp(f, "name") == 0) ++names;
            } while (ts_tree_cursor_goto_next_sibling(&cursor));
        }
        ts_tree_cursor_delete(&cursor);
        count += names > 0 ? names : 1;
    }
    return static_cast<uint8_t>(std::min(count, 255));
}

void UnifiedExtractor::describe_callable(Symbol& sym, TSNode node) {
    sym.parameter_count = count_parameter_names(node);
    sym.visibility = effective_visibility(node);
    sym.abstract_method = is_abstract_method(node);
    sym.test_scaffold = lang_ == LangId::Rust && is_rust_test_scaffold(node);
}

void UnifiedExtractor::extract_function(TSNode node,
                                        std::string_view node_type) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    std::string_view name;
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (!ts_node_is_null(name_node)) {
        name = node_text(name_node);
    }

    // C++ function_definition: declarator -> declarator. Pointer/reference
    // return types wrap the function_declarator in pointer_declarator /
    // reference_declarator layers; without peeling them, `void* f(size_t)`
    // extracted the NAME "f(size_t bytes)" — a symbol no reference can
    // ever resolve to by name. Shared peel: cpp_function_declarator_name.
    if (name.empty()) {
        TSNode peeled = cpp_function_declarator_name(node);
        if (!ts_node_is_null(peeled)) {
            name = node_text(peeled);
        }
    }

    // Kotlin function_declaration is fieldless: the name is a simple_identifier
    // child rather than a `name` field.
    if (name.empty() && lang_ == LangId::Kotlin) {
        TSNode n = first_named_child_typed(node, "simple_identifier");
        if (!ts_node_is_null(n)) name = node_text(n);
    }

    if (name.empty() && node_type != "func_literal" &&
        node_type != "arrow_function") {
        return;
    }

    bool is_member = false;
    if (lang_ == LangId::Kotlin || lang_ == LangId::Zig) {
        for (auto it = scope_stack_.rbegin(); it != scope_stack_.rend(); ++it) {
            if (it->scope_type == ScopeType::Class ||
                it->scope_type == ScopeType::Interface ||
                it->scope_type == ScopeType::Struct) {
                is_member = true;
                break;
            }
            if (it->scope_type == ScopeType::Function ||
                it->scope_type == ScopeType::Method)
                break;
        }
    }

    add_block(name, is_member ? BlockType::Method : BlockType::Function, start,
              end);
    describe_callable(
        add_symbol(name, is_member ? SymbolType::Method : SymbolType::Function,
                   start, end),
        node);
}

// Declared visibility adjusted for Rust semantics: no `pub` means
// crate-private, and anything inside a `mod tests` block is test scaffolding
// (ripgrep audit: #[cfg(test)] helpers dominated entry points, smells, and
// vocabulary because they all counted as exported).
SymbolVisibility UnifiedExtractor::effective_visibility(TSNode node) {
    SymbolVisibility v = scan_declared_visibility(node);
    if (lang_ == LangId::Rust) {
        if (is_rust_test_scaffold(node)) return SymbolVisibility::Private;
        if (v == SymbolVisibility::Default) return SymbolVisibility::Private;
    }
    if (lang_ == LangId::CSharp && v == SymbolVisibility::Default)
        return csharp_default_visibility(node);
    return v;
}

// No body here because other code in the index has it: an interface or abstract
// method, the declaring half of a partial one. An extern or native method is
// not one of them: its declaration is all there is.
bool UnifiedExtractor::is_abstract_method(TSNode node) {
    if (lang_ == LangId::Kotlin) {
        if (get_node_type(node) != "function_declaration" ||
            !ts_node_is_null(first_named_child_typed(node, "function_body")))
            return false;
    } else if (lang_ == LangId::CSharp || lang_ == LangId::Java ||
               lang_ == LangId::PHP) {
        if (get_node_type(node) != "method_declaration" ||
            !ts_node_is_null(ts_node_child_by_field_name(
                node, "body", static_cast<uint32_t>(std::strlen("body")))))
            return false;
    } else {
        return false;
    }
    auto is_foreign = [&](TSNode modifier) {
        const std::string_view text = node_text(modifier);
        return text == "extern" || text == "native" || text == "external";
    };
    const uint32_t count = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_named_child(node, i);
        // C# has a node per modifier, Java and Kotlin one around them all,
        // annotations included.
        const std::string_view type = get_node_type(child);
        if (type != "modifier" && type != "modifiers") continue;
        if (is_foreign(child)) return false;
        const uint32_t parts = ts_node_child_count(child);
        for (uint32_t j = 0; j < parts; ++j) {
            if (is_foreign(ts_node_child(child, j))) return false;
        }
    }
    return true;
}

// Declared visibility from modifier children (PHP visibility_modifier, C#/
// Java modifier tokens, TS accessibility_modifier, Kotlin modifiers). This
// field previously had NO writer anywhere, so every private method counted
// as exported API (guzzle claimed 360 exported vs ~202 actual public
// functions — 2026-08-26 re-panel finding).
SymbolVisibility UnifiedExtractor::scan_declared_visibility(TSNode node) {
    auto classify = [](std::string_view t) {
        if (t == "private") return SymbolVisibility::Private;
        if (t == "protected") return SymbolVisibility::Protected;
        if (t == "public") return SymbolVisibility::Public;
        if (t == "internal") return SymbolVisibility::Internal;
        // Rust: `pub` is public; `pub(crate)`/`pub(super)`/`pub(in ...)`
        // are crate-internal, not exported API (ripgrep surfaced a
        // pub(crate) parser as its top entry point).
        if (t == "pub") return SymbolVisibility::Public;
        if (t.rfind("pub(", 0) == 0) return SymbolVisibility::Internal;
        return SymbolVisibility::Default;
    };
    uint32_t n = ts_node_child_count(node);
    for (uint32_t i = 0; i < n; ++i) {
        TSNode c = ts_node_child(node, i);
        std::string_view ct = get_node_type(c);
        // Modifiers precede the body in every grammar we handle.
        if (ct == "block" || ct == "compound_statement" ||
            ct == "statement_block")
            break;
        // Wrapper nodes: the keyword is the node's TEXT (PHP
        // visibility_modifier) or a child token (Java/Kotlin modifiers).
        if (ct == "visibility_modifier" || ct == "accessibility_modifier") {
            auto v = classify(node_text(c));
            if (v != SymbolVisibility::Default) return v;
        } else if (ct == "modifiers" || ct == "modifier") {
            uint32_t m = ts_node_child_count(c);
            for (uint32_t j = 0; j < m; ++j) {
                auto v = classify(get_node_type(ts_node_child(c, j)));
                if (v != SymbolVisibility::Default) return v;
            }
        } else {
            // Bare keyword tokens (C# grammar emits them as direct children).
            auto v = classify(ct);
            if (v != SymbolVisibility::Default) return v;
        }
    }
    return SymbolVisibility::Default;
}

Symbol* UnifiedExtractor::extract_method(TSNode node) {
    Symbol* sym = add_declaration(node, field(node, "name"), SymbolType::Method,
                                  BlockType::Method);
    if (sym != nullptr) describe_callable(*sym, node);
    return sym;
}

void UnifiedExtractor::add_prototype(TSNode node, TSNode name_node,
                                     SymbolType type, bool abstract) {
    Symbol* sym = add_declaration(node, name_node, type);
    if (sym == nullptr) return;
    describe_callable(*sym, node);
    // Of this function: `void f(int), g(int, int);` declares two.
    sym->parameter_count = count_parameter_names(ts_node_parent(name_node));
    sym->declaration_only = true;
    sym->abstract_method = abstract;
    note_declaration(node, extract_signature(node));
}

void UnifiedExtractor::extract_function_definition_method(TSNode node) {
    // Python's name field; C/C++ declarator peel — one shared resolver.
    std::string_view name = extract_function_name(node, "function_definition");
    if (name.empty()) return;
    const bool is_constructor = name == enclosing_class_name();
    const TSPoint start = declaration_start(node);
    const TSPoint end = ts_node_end_point(node);
    add_block(name, is_constructor ? BlockType::Constructor : BlockType::Method,
              start, end);
    add_symbol(name,
               is_constructor ? SymbolType::Constructor : SymbolType::Method,
               start, end)
        .parameter_count = count_parameter_names(node);
}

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

void UnifiedExtractor::extract_class(TSNode node) {
    TSNode name_node = field(node, "name");
    // Kotlin class_declaration is fieldless: the name is a type_identifier child.
    if (ts_node_is_null(name_node) && lang_ == LangId::Kotlin)
        name_node = first_named_child_typed(node, "type_identifier");

    SymbolType symbol_type = SymbolType::Class;
    BlockType block_type = BlockType::Class;
    if (lang_ == LangId::Kotlin) {
        const uint32_t count = ts_node_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            const std::string_view child_type =
                get_node_type(ts_node_child(node, i));
            if (child_type == "interface") {
                symbol_type = SymbolType::Interface;
                block_type = BlockType::Interface;
                break;
            }
            if (child_type == "enum") {
                symbol_type = SymbolType::Enum;
                block_type = BlockType::Enum;
                break;
            }
        }
    }
    add_declaration(node, name_node, symbol_type, block_type);
}

void UnifiedExtractor::extract_type_alias(TSNode node) {
    TSNode name_node = field(node, "name");
    // Kotlin's `type_alias` is fieldless: the name is a type_identifier child.
    if (ts_node_is_null(name_node) && lang_ == LangId::Kotlin)
        name_node = first_named_child_typed(node, "type_identifier");
    add_declaration(node, name_node, SymbolType::Type, BlockType::Other);
}

void UnifiedExtractor::extract_variable(TSNode node) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    // C# `var (a, b) = pair;` has the pattern without a field name.
    if (ts_node_is_null(name_node)) name_node = ts_node_named_child(node, 0);
    if (ts_node_is_null(name_node)) return;
    const std::string_view type = get_node_type(name_node);
    if (type == "object_pattern" || type == "array_pattern" ||
        type == "tuple_pattern") {
        extract_pattern_variables(name_node);
        return;
    }
    add_declaration(node, name_node, SymbolType::Variable);
}

// `{ a, b: c = 1, ...rest }` declares a, c and rest. b is the property that
// is read, and a default value or a computed key declares nothing.
void UnifiedExtractor::pattern_names(TSNode pattern, int depth,
                                     std::vector<TSNode>& names) {
    // visit_node stops at the same depth and says so.
    if (depth >= kMaxVisitDepth) return;
    const std::string_view type = get_node_type(pattern);
    if (type == "identifier" ||
        type == "shorthand_property_identifier_pattern") {
        names.push_back(pattern);
        return;
    }
    const char* declaring_field = nullptr;
    if (type == "pair_pattern") {
        declaring_field = "value";
    } else if (type == "assignment_pattern" ||
               type == "object_assignment_pattern") {
        declaring_field = "left";
    }
    if (declaring_field != nullptr) {
        TSNode child = ts_node_child_by_field_name(
            pattern, declaring_field,
            static_cast<uint32_t>(std::strlen(declaring_field)));
        if (!ts_node_is_null(child)) pattern_names(child, depth + 1, names);
        return;
    }
    if (type != "object_pattern" && type != "array_pattern" &&
        type != "rest_pattern" && type != "tuple_pattern" &&
        type != "pattern_list" && type != "list_pattern" &&
        type != "list_splat_pattern" && type != "expression_list") {
        return;
    }
    const uint32_t count = ts_node_named_child_count(pattern);
    for (uint32_t i = 0; i < count; ++i) {
        pattern_names(ts_node_named_child(pattern, i), depth + 1, names);
    }
}

void UnifiedExtractor::extract_pattern_variables(TSNode pattern) {
    std::vector<TSNode> names;
    pattern_names(pattern, visit_depth_, names);
    for (TSNode name : names) {
        add_declaration(name, name, SymbolType::Variable);
    }
}

void UnifiedExtractor::extract_field(TSNode node) {
    std::string_view name;
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        std::string_view ct = get_node_type(child);
        if (ct == "field_identifier" || ct == "identifier") {
            name = node_text(child);
            break;
        }
    }
    if (name.empty()) {
        // Java and C# wrap field names in variable_declarator nodes. Prefer
        // that node's `name` field over an arbitrary descendant identifier,
        // which could be the declared type instead.
        std::vector<TSNode> stack{node};
        while (!stack.empty() && name.empty()) {
            TSNode current = stack.back();
            stack.pop_back();
            if (get_node_type(current) == "variable_declarator") {
                TSNode name_node = ts_node_child_by_field_name(
                    current, "name",
                    static_cast<uint32_t>(std::strlen("name")));
                if (!ts_node_is_null(name_node)) name = node_text(name_node);
                continue;
            }
            const uint32_t child_count = ts_node_child_count(current);
            for (uint32_t i = 0; i < child_count; ++i) {
                stack.push_back(ts_node_child(current, i));
            }
        }
    }
    if (name.empty()) return;
    add_symbol(name, SymbolType::Field, declaration_start(node),
               ts_node_end_point(node));
}

// ---------------------------------------------------------------------------
// Declaration metadata extraction
// ---------------------------------------------------------------------------

void UnifiedExtractor::process_declaration_node(TSNode node,
                                                std::string_view node_type) {
    if (!is_declaration_node(node_type)) return;
    const bool callable =
        node_type == "function_declaration" ||
        node_type == "function_definition" || node_type == "function_item" ||
        node_type == "method_declaration" ||
        node_type == "method_definition" || node_type == "method" ||
        node_type == "singleton_method";
    note_declaration(node, callable ? extract_signature(node) : std::string{});
}

void UnifiedExtractor::note_declaration(TSNode node, std::string signature) {
    std::string doc_comment = extract_doc_comment(node);

    TSPoint start = declaration_start(node);
    PositionKey key{static_cast<int>(start.row),
                    static_cast<int>(start.column)};

    DeclarationInfo info;
    info.signature = std::move(signature);
    info.doc_comment = std::move(doc_comment);
    // try_emplace keeps first-wins, matching the old front-to-back scan.
    declarations_.try_emplace(key, std::move(info));
}

std::string UnifiedExtractor::extract_signature(TSNode node) {
    TSNode first = first_declaring_child(node);
    uint32_t start_byte =
        ts_node_start_byte(ts_node_is_null(first) ? node : first);
    uint32_t end_byte = ts_node_end_byte(node);

    // Exclude the body
    TSNode body = ts_node_child_by_field_name(
        node, "body", static_cast<uint32_t>(std::strlen("body")));
    if (!ts_node_is_null(body)) {
        end_byte = ts_node_start_byte(body);
    }

    if (start_byte >= content_.size() || end_byte > content_.size()) {
        return {};
    }

    std::string sig(content_.substr(start_byte, end_byte - start_byte));
    // Trim whitespace and trailing {
    while (!sig.empty() && (sig.back() == ' ' || sig.back() == '\t' ||
                             sig.back() == '\n' || sig.back() == '\r')) {
        sig.pop_back();
    }
    if (!sig.empty() && sig.back() == '{') {
        sig.pop_back();
        while (!sig.empty() && (sig.back() == ' ' || sig.back() == '\t')) {
            sig.pop_back();
        }
    }
    return sig;
}

std::string UnifiedExtractor::extract_doc_comment(TSNode node) {
    if (lang_ == LangId::Python) {
        if (auto text = python_docstring(node); !text.empty()) {
            return std::string(text);
        }
    }
    // The comment stands above the whole of `export class`, `@decorated def`
    // and `template <...> class`.
    for (TSNode around = ts_node_parent(node); !ts_node_is_null(around);
         around = ts_node_parent(around)) {
        const std::string_view type = get_node_type(around);
        if (type != "export_statement" && type != "decorated_definition" &&
            type != "template_declaration") {
            break;
        }
        node = around;
    }
    TSNode prev = ts_node_prev_sibling(node);
    // A Rust attribute is a sibling between the two.
    while (!ts_node_is_null(prev) && get_node_type(prev) == "attribute_item") {
        node = prev;
        prev = ts_node_prev_sibling(node);
    }
    if (ts_node_is_null(prev)) return {};

    std::string_view prev_type = get_node_type(prev);
    if (prev_type != "comment" && prev_type != "line_comment" &&
        prev_type != "block_comment") {
        return {};
    }
    // A blank line between them: the comment is about something else.
    if (ts_node_end_point(prev).row + 1 < ts_node_start_point(node).row) {
        return {};
    }

    // A comment that starts on the same line its OWN preceding sibling ends
    // is a trailing comment on that prior construct (e.g. `}  // namespace`
    // closing a namespace/block), not a doc comment for `node`. Without this
    // check that trailing comment gets misattributed as node's doc comment.
    TSNode before_comment = ts_node_prev_sibling(prev);
    if (!ts_node_is_null(before_comment)) {
        uint32_t before_end_row = ts_node_end_point(before_comment).row;
        uint32_t comment_start_row = ts_node_start_point(prev).row;
        if (before_end_row == comment_start_row) return {};
    }

    // `/// <summary>` and its neighbours are one comment node per line: the
    // comment of the declaration is the whole block above it.
    TSNode first = prev;
    while (node_text(first).starts_with("//")) {
        TSNode above = ts_node_prev_sibling(first);
        if (ts_node_is_null(above) || get_node_type(above) != prev_type ||
            !node_text(above).starts_with("//") ||
            ts_node_end_point(above).row + 1 !=
                ts_node_start_point(first).row) {
            break;
        }
        // A comment behind code on its line belongs to that code.
        TSNode code = ts_node_prev_sibling(above);
        if (!ts_node_is_null(code) &&
            get_node_type(code) != prev_type &&
            ts_node_end_point(code).row == ts_node_start_point(above).row) {
            break;
        }
        first = above;
    }
    const uint32_t begin = ts_node_start_byte(first);
    const uint32_t end = ts_node_end_byte(prev);
    if (begin >= end || end > content_.size()) return {};
    return std::string(content_.substr(begin, end - begin));
}

}  // namespace lci::parser
