#include <lci/parser/parser.h>
#include "unified_extractor_internal.h"
#include <lci/parser/unified_extractor.h>
#include <lci/analysis/finding_suppressions.h>

#include <lci/language_map.h>

#include <lci/analysis/side_effect_analyzer.h>

#include <absl/container/flat_hash_set.h>
#include <tree_sitter/api.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <string>

namespace lci::parser {


uint8_t UnifiedExtractor::count_parameter_names(TSNode node) {
    // The "parameters" field name is shared by the Go / JS / TS / Python /
    // Java / C# / PHP / Rust / Kotlin function-and-method grammars (same
    // contract register_function_signature relies on); C++ nests it behind
    // the function_definition -> (nested) declarator chain.
    auto field = [](TSNode n, const char* name) {
        return ts_node_child_by_field_name(
            n, name, static_cast<uint32_t>(std::strlen(name)));
    };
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

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = is_member ? BlockType::Method : BlockType::Function;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = is_member ? SymbolType::Method : SymbolType::Function;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    sym.parameter_count = count_parameter_names(node);
    sym.visibility = effective_visibility(node);
    sym.abstract_method = is_abstract_method(node);
    sym.test_scaffold =
        lang_ == LangId::Rust && is_rust_test_scaffold(node);
    symbols_.push_back(std::move(sym));
}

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

void UnifiedExtractor::extract_method(TSNode node,
                                      [[maybe_unused]] std::string_view node_type) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Method;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Method;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    sym.parameter_count = count_parameter_names(node);
    sym.visibility = effective_visibility(node);
    sym.abstract_method = is_abstract_method(node);
    sym.test_scaffold =
        lang_ == LangId::Rust && is_rust_test_scaffold(node);
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_function_definition_method(TSNode node) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    // Python's name field; C/C++ declarator peel — one shared resolver.
    std::string_view name = extract_function_name(node, "function_definition");
    if (name.empty()) return;
    const bool is_constructor = name == enclosing_class_name();

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = is_constructor ? BlockType::Constructor : BlockType::Method;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = is_constructor ? SymbolType::Constructor : SymbolType::Method;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    sym.parameter_count = count_parameter_names(node);
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_rust_method(TSNode node) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Method;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Method;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    sym.parameter_count = count_parameter_names(node);
    sym.visibility = effective_visibility(node);
    sym.test_scaffold =
        lang_ == LangId::Rust && is_rust_test_scaffold(node);
    // Rust trait method declarations (`fn method(&self);`) carry no body.
    if (get_node_type(node) == "function_signature_item")
        sym.declaration_only = true;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_arrow_function_dual(TSNode func_node,
                                                   TSNode decl_node) {
    TSPoint start = ts_node_start_point(decl_node);
    TSPoint end = ts_node_end_point(func_node);

    TSNode name_node = ts_node_child_by_field_name(
        decl_node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Function;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    // Function symbol
    Symbol func_sym;
    func_sym.name = std::string(name);
    func_sym.type = SymbolType::Function;
    func_sym.file_id = file_id_;
    func_sym.line = static_cast<int>(start.row) + 1;
    func_sym.column = static_cast<int>(start.column) + 1;
    func_sym.end_line = static_cast<int>(end.row) + 1;
    func_sym.end_column = static_cast<int>(end.column) + 1;
    func_sym.parameter_count = count_parameter_names(func_node);
    symbols_.push_back(std::move(func_sym));

    // Variable symbol (dual nature)
    Symbol var_sym;
    var_sym.name = std::string(name);
    var_sym.type = SymbolType::Variable;
    var_sym.file_id = file_id_;
    var_sym.line = static_cast<int>(start.row) + 1;
    var_sym.column = static_cast<int>(start.column) + 1;
    var_sym.end_line = static_cast<int>(end.row) + 1;
    var_sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(var_sym));
}

void UnifiedExtractor::extract_class(TSNode node,
                                     [[maybe_unused]] std::string_view node_type) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    // Kotlin class_declaration is fieldless: the name is a type_identifier child.
    if (ts_node_is_null(name_node) && lang_ == LangId::Kotlin)
        name_node = first_named_child_typed(node, "type_identifier");
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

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

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = block_type;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = symbol_type;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_interface(TSNode node) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Interface;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Interface;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_type_declaration(TSNode node) {
    // `type ( ... )` declares several types at once. The scan used to stop at
    // the first type_spec, so every member after it vanished, and the one it
    // kept was stamped with the DECLARATION's span — pointing a reader at
    // `type (` for a type well below it. Each spec is its own symbol with its
    // own span; a single-line `type Foo struct{}` has exactly one and is
    // unaffected.
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode spec = ts_node_child(node, i);
        if (get_node_type(spec) != "type_spec") continue;

        // By field: in `type Key string` the type is a type_identifier too.
        const TSNode name_node = field(spec, "name");
        if (ts_node_is_null(name_node)) continue;
        std::string name(node_text(name_node));
        SymbolType sym_type = SymbolType::Type;
        BlockType blk_type = BlockType::Other;
        TSNode iface_node{};
        TSNode struct_node{};
        uint32_t spec_count = ts_node_child_count(spec);
        for (uint32_t j = 0; j < spec_count; ++j) {
            TSNode sc = ts_node_child(spec, j);
            std::string_view sct = get_node_type(sc);
            if (sct == "struct_type") {
                sym_type = SymbolType::Struct;
                blk_type = BlockType::Struct;
                struct_node = sc;
            } else if (sct == "interface_type") {
                sym_type = SymbolType::Interface;
                blk_type = BlockType::Interface;
                iface_node = sc;
            }
        }
        if (name.empty()) continue;

        TSPoint start = ts_node_start_point(spec);
        TSPoint end = ts_node_end_point(spec);

        BlockBoundary block;
        block.start = static_cast<int>(start.row);
        block.end = static_cast<int>(end.row);
        block.type = blk_type;
        block.name = name;
        blocks_.push_back(std::move(block));

        Symbol sym;
        sym.name = std::move(name);
        sym.type = sym_type;
        sym.file_id = file_id_;
        sym.line = static_cast<int>(start.row) + 1;
        sym.column = static_cast<int>(start.column) + 1;
        sym.end_line = static_cast<int>(end.row) + 1;
        sym.end_column = static_cast<int>(end.column) + 1;
        symbols_.push_back(std::move(sym));

        // Go struct field types: record (StructName, field, bareType) so a
        // field-access method call (e.App.Method(), App is a field of e's
        // type) can resolve cross-file through the field's type.
        if (!ts_node_is_null(struct_node)) {
            const std::string& struct_name = symbols_.back().name;
            uint32_t sc2 = ts_node_named_child_count(struct_node);
            for (uint32_t k = 0; k < sc2; ++k) {
                TSNode fdl = ts_node_named_child(struct_node, k);
                if (get_node_type(fdl) != "field_declaration_list") continue;
                uint32_t fn = ts_node_named_child_count(fdl);
                for (uint32_t m = 0; m < fn; ++m) {
                    TSNode fd = ts_node_named_child(fdl, m);
                    if (get_node_type(fd) != "field_declaration") continue;
                    TSNode fnm = ts_node_child_by_field_name(
                        fd, "name", static_cast<uint32_t>(4));
                    TSNode fty = ts_node_child_by_field_name(
                        fd, "type", static_cast<uint32_t>(4));
                    if (ts_node_is_null(fnm) || ts_node_is_null(fty)) continue;
                    // Bare field type: strip leading *, &, [], and the pkg.
                    // qualifier (core.App -> App), matching go_bare_type.
                    std::string_view tv = node_text(fty);
                    size_t bi = 0;
                    while (bi < tv.size() &&
                           (tv[bi] == '*' || tv[bi] == '&' ||
                            tv[bi] == '[' || tv[bi] == ']'))
                        ++bi;
                    tv = tv.substr(bi);
                    if (auto d = tv.rfind('.'); d != std::string_view::npos)
                        tv = tv.substr(d + 1);
                    std::string bt(tv);
                    if (!bt.empty())
                        field_types_.push_back(
                            {struct_name, std::string(node_text(fnm)), bt});
                }
            }
        }

        // Interface method DECLARATIONS are symbols: an interface-typed call
        // (`app.Bootstrap()` on `app App`) names the spec, and without a
        // symbol for it every interface-mediated call dropped silently
        // (~20% refs recall, 2026-08-30 battery audit). The interface also
        // contributes an Interface scope so the spec's receiver-type match
        // works (`App.Bootstrap` -> the spec under scope App).
        if (!ts_node_is_null(iface_node)) {
            ScopeInfo iface_scope;
            iface_scope.type = ScopeType::Interface;
            iface_scope.name = symbols_.back().name;
            iface_scope.start_line = static_cast<int>(start.row) + 1;
            iface_scope.end_line = static_cast<int>(end.row) + 1;
            scopes_.push_back(std::move(iface_scope));

            uint32_t mc = ts_node_named_child_count(iface_node);
            for (uint32_t m = 0; m < mc; ++m) {
                TSNode elem = ts_node_named_child(iface_node, m);
                std::string_view et = get_node_type(elem);
                if (et != "method_elem" && et != "method_spec") continue;
                TSNode mn = ts_node_child_by_field_name(
                    elem, "name", static_cast<uint32_t>(4));
                if (ts_node_is_null(mn)) continue;
                TSPoint ms = ts_node_start_point(elem);
                TSPoint me = ts_node_end_point(elem);
                Symbol spec_sym;
                spec_sym.name = std::string(node_text(mn));
                spec_sym.type = SymbolType::Method;
                spec_sym.file_id = file_id_;
                spec_sym.line = static_cast<int>(ms.row) + 1;
                spec_sym.column = static_cast<int>(ms.column) + 1;
                spec_sym.end_line = static_cast<int>(me.row) + 1;
                spec_sym.end_column = static_cast<int>(me.column) + 1;
                spec_sym.parameter_count = count_parameter_names(elem);
                spec_sym.declaration_only = true;
                symbols_.push_back(std::move(spec_sym));
            }
        }
    }
}

void UnifiedExtractor::extract_type_alias(TSNode node) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    // Kotlin's `type_alias` is fieldless: the name is a type_identifier child.
    if (ts_node_is_null(name_node) && lang_ == LangId::Kotlin)
        name_node = first_named_child_typed(node, "type_identifier");
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Other;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Type;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

// C-family `typedef ... Name;`. `typedef struct X {...} X;` yields BOTH
// X:struct (the specifier) and X:type (this alias); an anonymous
// `typedef struct {...} Anon, *AnonPtr;` yields Anon:type and AnonPtr:type.
void UnifiedExtractor::extract_c_typedef(TSNode node) {
    const TSPoint start = declaration_start(node);
    const TSPoint end = ts_node_end_point(node);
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
        const std::string_view name = node_text(name_node);
        if (name.empty()) continue;

        Symbol sym;
        sym.name = std::string(name);
        sym.type = SymbolType::Type;
        sym.file_id = file_id_;
        sym.line = static_cast<int>(start.row) + 1;
        sym.column = static_cast<int>(start.column) + 1;
        sym.end_line = static_cast<int>(end.row) + 1;
        sym.end_column = static_cast<int>(end.column) + 1;
        symbols_.push_back(std::move(sym));
    }
}

void UnifiedExtractor::extract_rust_type_item(TSNode node) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Type;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_rust_const(TSNode node, SymbolType kind) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    Symbol sym;
    sym.name = std::string(name);
    sym.type = kind;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_rust_union(TSNode node) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Struct;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Struct;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_rust_macro(TSNode node) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Function;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_kotlin_companion(TSNode node) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    // tree-sitter-kotlin is fieldless; a named companion carries a
    // type_identifier, an anonymous one does not.
    TSNode name_node = first_named_child_typed(node, "type_identifier");
    std::string name = ts_node_is_null(name_node)
                           ? std::string("Companion")
                           : std::string(node_text(name_node));
    if (name.empty()) return;

    Symbol sym;
    sym.name = std::move(name);
    sym.type = SymbolType::Companion;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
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
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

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

    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    Symbol sym;
    sym.name = std::string(name);
    sym.type = kind;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_struct(TSNode node) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Struct;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Struct;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::add_enum_member(TSNode name_node) {
    if (ts_node_is_null(name_node)) return;
    add_symbol(node_text(name_node), SymbolType::EnumMember, name_node);
}

void UnifiedExtractor::extract_enum(TSNode node) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Enum;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Enum;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_trait(TSNode node) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Trait;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Trait;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_impl(TSNode node) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    std::string name;
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        std::string_view ct = get_node_type(child);
        if (ct == "type_identifier" || ct == "generic_type") {
            name = std::string(node_text(child));
            break;
        }
    }
    if (name.empty()) name = "impl";

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Impl;
    block.name = name;
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::move(name);
    sym.type = SymbolType::Impl;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_module(TSNode node) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Module;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Module;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_namespace(TSNode node) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Namespace;
    block.name = std::string(name);
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Namespace;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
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
    add_symbol(node_text(name_node), SymbolType::Variable, node);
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
        add_symbol(node_text(name), SymbolType::Variable, name);
    }
}

void UnifiedExtractor::add_symbol(std::string_view name, SymbolType type,
                                  TSNode span) {
    if (name.empty()) return;

    TSPoint start = ts_node_start_point(span);
    TSPoint end = ts_node_end_point(span);

    Symbol sym;
    sym.name = std::string(name);
    sym.type = type;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

// Python `name = value`. A module-level (`X = 1`) or class-body (`Y = 2`)
// assignment declares data; inside a function body the same syntax is a local
// and must not be indexed as a module symbol. Only a bare identifier target is
// a declaration here, alone or in `a, b = ...`; `self.x = ...` and
// `a[i] = ...` are not (their left side is an attribute / subscript node).
void UnifiedExtractor::extract_python_assignment(TSNode node) {
    TSNode left = ts_node_child_by_field_name(
        node, "left", static_cast<uint32_t>(std::strlen("left")));
    if (ts_node_is_null(left)) {
        // tree-sitter-python leaves the target unnamed; the first named child
        // is the left-hand side.
        if (ts_node_named_child_count(node) == 0) return;
        left = ts_node_named_child(node, 0);
    }
    const std::string_view left_type = get_node_type(left);
    if (left_type != "identifier" && left_type != "pattern_list" &&
        left_type != "tuple_pattern" && left_type != "list_pattern") {
        return;
    }

    // Function/method body: a local, not a top-level symbol.
    if (!scope_stack_.empty()) {
        const ScopeType enclosing = scope_stack_.back().scope_type;
        if (enclosing == ScopeType::Function || enclosing == ScopeType::Method)
            return;
    }

    extract_pattern_variables(left);
}

// Ruby `CONST = value` -> Constant. Constants are the only file/class-level
// assignment Ruby exposes as a named, resolvable entity; local assignments
// (`x = 1`) stay locals and are not indexed.
void UnifiedExtractor::extract_ruby_constant(TSNode node) {
    TSNode left = ts_node_child_by_field_name(
        node, "left", static_cast<uint32_t>(std::strlen("left")));
    if (ts_node_is_null(left)) {
        if (ts_node_named_child_count(node) == 0) return;
        left = ts_node_named_child(node, 0);
    }
    if (get_node_type(left) != "constant") return;

    std::string_view name = node_text(left);
    if (name.empty()) return;

    TSPoint start = ts_node_start_point(left);
    TSPoint end = ts_node_end_point(left);

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Constant;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

// Ruby `attr_accessor :a, :b` (also `attr_reader`/`attr_writer`): one Method
// symbol per symbol argument. The call has no `def` body, so without this they
// are invisible to list_symbols/def even though Ruby defines them.
void UnifiedExtractor::extract_ruby_attr_accessor(TSNode node) {
    TSNode method = ts_node_child_by_field_name(
        node, "method", static_cast<uint32_t>(std::strlen("method")));
    if (ts_node_is_null(method)) {
        if (ts_node_named_child_count(node) == 0) return;
        method = ts_node_named_child(node, 0);
    }
    const std::string_view method_name = node_text(method);
    if (method_name != "attr_accessor" && method_name != "attr_reader" &&
        method_name != "attr_writer") {
        return;
    }

    TSNode args = ts_node_child_by_field_name(
        node, "arguments", static_cast<uint32_t>(std::strlen("arguments")));
    if (ts_node_is_null(args)) {
        for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
            TSNode c = ts_node_named_child(node, i);
            if (get_node_type(c) == "argument_list") {
                args = c;
                break;
            }
        }
    }
    if (ts_node_is_null(args)) return;

    uint32_t count = ts_node_named_child_count(args);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode arg = ts_node_named_child(args, i);
        std::string_view type = get_node_type(arg);
        if (type != "simple_symbol" && type != "symbol") continue;
        // simple_symbol text includes the leading ':'; drop it.
        std::string_view name = node_text(arg);
        if (!name.empty() && name.front() == ':') name = name.substr(1);
        if (name.empty()) continue;

        TSPoint start = ts_node_start_point(arg);
        TSPoint end = ts_node_end_point(arg);

        Symbol sym;
        sym.name = std::string(name);
        sym.type = SymbolType::Method;
        sym.file_id = file_id_;
        sym.line = static_cast<int>(start.row) + 1;
        sym.column = static_cast<int>(start.column) + 1;
        sym.end_line = static_cast<int>(end.row) + 1;
        sym.end_column = static_cast<int>(end.column) + 1;
        symbols_.push_back(std::move(sym));
    }
}

void UnifiedExtractor::extract_go_variable(TSNode node,
                                           std::string_view node_type) {
    const bool is_const = node_type == "const_declaration";
    const std::string_view spec_type = is_const ? "const_spec" : "var_spec";
    const SymbolType st =
        is_const ? SymbolType::Constant : SymbolType::Variable;

    // A grouped declaration — `var ( ... )` — nests its specs inside a list
    // node, so they are NOT direct children the way a single-line `var x = 1`
    // spec is. Scanning only depth 1 dropped every grouped name: gin's
    // binding/form_mapping.go indexed nothing before line 32, losing the
    // three package-level errors above it, while references to them still
    // resolved. Descend instead of matching the wrapper by name, which keeps
    // this working if the grammar renames or re-nests the list.
    std::vector<TSNode> stack{node};
    std::vector<TSNode> specs;
    while (!stack.empty()) {
        TSNode n = stack.back();
        stack.pop_back();
        uint32_t count = ts_node_child_count(n);
        for (uint32_t i = 0; i < count; ++i) {
            TSNode child = ts_node_child(n, i);
            std::string_view ct = get_node_type(child);
            if (ct == spec_type) {
                specs.push_back(child);
            } else if (!ts_node_is_named(child) || ct.find("list") !=
                                                       std::string_view::npos) {
                // Punctuation and the spec-list wrapper; nothing else can
                // hold a spec, so the walk stays shallow.
                stack.push_back(child);
            }
        }
    }
    // Source order: the stack walk visits children back to front.
    std::sort(specs.begin(), specs.end(), [](TSNode a, TSNode b) {
        return ts_node_start_byte(a) < ts_node_start_byte(b);
    });

    for (TSNode spec : specs) {
        // Each name carries its OWN span. The declaration's span covers the
        // whole block, which would point a reader at `var (` for a symbol
        // well below it.
        TSPoint start = ts_node_start_point(spec);
        TSPoint end = ts_node_end_point(spec);
        uint32_t spec_count = ts_node_child_count(spec);
        for (uint32_t j = 0; j < spec_count; ++j) {
            TSNode sc = ts_node_child(spec, j);
            if (get_node_type(sc) != "identifier") continue;
            Symbol sym;
            sym.name = std::string(node_text(sc));
            sym.type = st;
            sym.file_id = file_id_;
            sym.line = static_cast<int>(start.row) + 1;
            sym.column = static_cast<int>(start.column) + 1;
            sym.end_line = static_cast<int>(end.row) + 1;
            sym.end_column = static_cast<int>(end.column) + 1;
            symbols_.push_back(std::move(sym));
        }
    }
}

void UnifiedExtractor::extract_constructor(TSNode node) {
    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    BlockBoundary block;
    block.start = static_cast<int>(start.row);
    block.end = static_cast<int>(end.row);
    block.type = BlockType::Constructor;
    block.name = "constructor";
    blocks_.push_back(std::move(block));

    Symbol sym;
    sym.name = "constructor";
    sym.type = SymbolType::Constructor;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

void UnifiedExtractor::extract_property(TSNode node) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (ts_node_is_null(name_node)) {
        name_node = ts_node_child_by_field_name(
            node, "property",
            static_cast<uint32_t>(std::strlen("property")));
    }
    if (ts_node_is_null(name_node)) return;
    std::string_view name = node_text(name_node);
    if (name.empty()) return;

    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Property;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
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
        if (!ts_node_is_null(id)) {
            add_symbol(node_text(id), SymbolType::Field, id);
        }
    }
}

// `type Service struct { Base; *Clock; http.Handler }`: an embedded field has
// a type and no name, and is called by the last name of its type.
void UnifiedExtractor::extract_go_embedded_field(TSNode node) {
    TSNode type = ts_node_child_by_field_name(
        node, "type", static_cast<uint32_t>(std::strlen("type")));
    if (ts_node_is_null(type)) return;
    if (get_node_type(type) == "generic_type") {
        type = ts_node_child_by_field_name(
            type, "type", static_cast<uint32_t>(std::strlen("type")));
        if (ts_node_is_null(type)) return;
    }
    if (get_node_type(type) == "qualified_type") {
        type = ts_node_child_by_field_name(
            type, "name", static_cast<uint32_t>(std::strlen("name")));
        if (ts_node_is_null(type)) return;
    }
    if (get_node_type(type) != "type_identifier") return;
    add_symbol(node_text(type), SymbolType::Field, type);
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

    TSPoint start = declaration_start(node);
    TSPoint end = ts_node_end_point(node);

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Field;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
}

bool UnifiedExtractor::is_arrow_function_declarator(TSNode node) {
    TSNode value = ts_node_child_by_field_name(
        node, "value", static_cast<uint32_t>(std::strlen("value")));
    if (ts_node_is_null(value)) return false;
    std::string_view vt = get_node_type(value);
    return vt == "arrow_function" || vt == "function_expression" ||
           vt == "generator_function";
}

// ---------------------------------------------------------------------------
// Import extraction
// ---------------------------------------------------------------------------

void UnifiedExtractor::extract_js_import(TSNode node) {
    TSNode source = ts_node_child_by_field_name(
        node, "source", static_cast<uint32_t>(std::strlen("source")));
    if (ts_node_is_null(source)) return;

    std::string path(node_text(source));
    // Remove surrounding quotes
    if (path.size() >= 2 &&
        (path.front() == '"' || path.front() == '\'')) {
        path = path.substr(1, path.size() - 2);
    }

    Import imp;
    imp.path = std::move(path);
    imp.file_id = file_id_;
    imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
    imports_.push_back(std::move(imp));
}

void UnifiedExtractor::extract_python_import(TSNode node) {
    Import imp;
    imp.path = std::string(node_text(node));
    imp.file_id = file_id_;
    imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
    imports_.push_back(std::move(imp));
}

void UnifiedExtractor::extract_go_import(TSNode node,
                                         std::string_view node_type) {
    if (node_type != "import_spec") return;

    TSNode path_node = ts_node_child_by_field_name(
        node, "path", static_cast<uint32_t>(std::strlen("path")));
    if (ts_node_is_null(path_node)) return;

    std::string path(node_text(path_node));
    // Remove surrounding quotes
    if (path.size() >= 2 && path.front() == '"') {
        path = path.substr(1, path.size() - 2);
    }

    Import imp;
    imp.path = std::move(path);
    imp.file_id = file_id_;
    imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
    imports_.push_back(std::move(imp));
}

// ---------------------------------------------------------------------------
// Declaration metadata extraction
// ---------------------------------------------------------------------------

void UnifiedExtractor::process_declaration_node(TSNode node,
                                                std::string_view node_type) {
    if (!is_declaration_node(node_type)) return;

    std::string signature = extract_signature(node, node_type);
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

std::string UnifiedExtractor::extract_signature(TSNode node,
                                                std::string_view node_type) {
    if (node_type != "function_declaration" &&
        node_type != "function_definition" && node_type != "function_item" &&
        node_type != "method_declaration" &&
        node_type != "method_definition" && node_type != "method" &&
        node_type != "singleton_method") {
        return {};
    }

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

std::string_view UnifiedExtractor::python_docstring(TSNode node) const {
    TSNode body = ts_node_child_by_field_name(
        node, "body", static_cast<uint32_t>(std::strlen("body")));
    if (ts_node_is_null(body)) return {};
    TSNode statement = ts_node_named_child(body, 0);
    if (ts_node_is_null(statement) ||
        get_node_type(statement) != "expression_statement") {
        return {};
    }
    TSNode text = ts_node_named_child(statement, 0);
    if (ts_node_is_null(text) || get_node_type(text) != "string") return {};
    return node_text(text);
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

// ---------------------------------------------------------------------------
// Reference extraction
// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------
// Complexity tracking
// ---------------------------------------------------------------------------

void UnifiedExtractor::count_complexity_point(TSNode node,
                                              std::string_view node_type) {
    if (complexity_stack_.empty()) return;
    // Only named nodes are decision points. Every bundled grammar also emits
    // ANONYMOUS keyword tokens whose type is the keyword itself (`if`,
    // `for`, `while`, `when`, `rescue`), so matching on the type alone
    // counted each `if` statement twice: once for `if_statement` and once
    // for its `if` token. Ruby's bare names (if, while, when, rescue,
    // conditional, binary, ...) are named statement nodes and still count.
    if (!ts_node_is_named(node)) return;
    int& top = complexity_stack_.back();

    if (node_type == "if_statement" || node_type == "if_expression" ||
        node_type == "if" || node_type == "unless" || node_type == "elsif" ||
        node_type == "elif_clause" ||            // Python
        node_type == "if_modifier" || node_type == "unless_modifier") {
        ++top;
    } else if (node_type == "for_statement" ||
               node_type == "for_range_statement" ||
               node_type == "for_in_statement" ||
               node_type == "foreach_statement" ||  // C# / PHP
               node_type == "while_statement" ||
               node_type == "do_while_statement" ||
               node_type == "while_expression" ||   // Rust
               node_type == "for_expression" ||     // Rust
               node_type == "for" || node_type == "while" ||
               node_type == "until" ||
               node_type == "while_modifier" ||
               node_type == "until_modifier") {
        ++top;
    } else if (node_type == "case_clause" || node_type == "case_statement" ||
               node_type == "expression_case" ||
               node_type == "type_case" ||
               node_type == "match_arm" ||          // Rust
               node_type == "when_entry" ||         // Kotlin
               node_type == "switch_case" ||        // JS / TS
               node_type == "switch_default" ||     // JS / TS
               node_type == "switch_label" ||       // Java
               node_type == "switch_section" ||     // C#
               node_type == "when" || node_type == "in_clause") {
        ++top;
    } else if (node_type == "conditional_expression" ||
               node_type == "ternary_expression" ||
               node_type == "conditional") {
        ++top;
    } else if (node_type == "catch_clause" ||
               node_type == "except_clause" ||
               node_type == "rescue" || node_type == "rescue_modifier") {
        ++top;
    } else if (node_type == "binary_expression" ||
               node_type == "boolean_operator" ||   // Python
               node_type == "binary") {
        if (ts_node_child_count(node) >= 3) {
            TSNode op = ts_node_child(node, 1);
            if (!ts_node_is_null(op)) {
                std::string_view op_type = get_node_type(op);
                if (op_type == "&&" || op_type == "||" ||
                    op_type == "and" || op_type == "or") {
                    ++top;
                }
            }
        }
    }
}


// ---------------------------------------------------------------------------
// C/C++ locals + parameters
// ---------------------------------------------------------------------------

bool UnifiedExtractor::is_c_family() const {
    return family_ == LangFamily::kCFamily;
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

}  // namespace

void UnifiedExtractor::extract_cpp_parameter(TSNode node) {
    if (!inside_function_definition(node)) return;
    TSNode decl = ts_node_child_by_field_name(
        node, "declarator", static_cast<uint32_t>(std::strlen("declarator")));
    if (ts_node_is_null(decl)) return;  // unnamed parameter
    TSNode id = declarator_identifier(decl);
    if (ts_node_is_null(id)) return;
    std::string_view name = node_text(id);
    if (name.empty()) return;

    TSPoint start = ts_node_start_point(id);
    TSPoint end = ts_node_end_point(id);
    int line = static_cast<int>(start.row) + 1;

    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Variable;
    sym.file_id = file_id_;
    sym.line = line;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));

    // Parameter marker scope (context_lookup_variables trap 6d): a
    // Variable-type scope whose name equals the symbol's own name marks it
    // as a parameter. This was previously producer-less in the port, so
    // only same-line-as-function parameters classified; wrapped signatures
    // mis-bucketed parameters as locals.
    ScopeInfo scope;
    scope.type = ScopeType::Variable;
    scope.name = std::string(name);
    scope.full_path = build_full_qualified_name(scope.name);
    scope.start_line = line;
    scope.end_line = line;
    scope.level = current_level_;
    scopes_.push_back(std::move(scope));
}

void UnifiedExtractor::extract_cpp_init_declarator(TSNode node) {
    if (!inside_function_definition(node)) return;
    TSNode decl = ts_node_child_by_field_name(
        node, "declarator", static_cast<uint32_t>(std::strlen("declarator")));
    if (ts_node_is_null(decl)) return;
    TSNode id = declarator_identifier(decl);
    if (ts_node_is_null(id)) return;
    std::string_view name = node_text(id);
    if (name.empty()) return;

    TSPoint start = ts_node_start_point(id);
    TSPoint end = ts_node_end_point(id);
    Symbol sym;
    sym.name = std::string(name);
    sym.type = SymbolType::Variable;
    sym.file_id = file_id_;
    sym.line = static_cast<int>(start.row) + 1;
    sym.column = static_cast<int>(start.column) + 1;
    sym.end_line = static_cast<int>(end.row) + 1;
    sym.end_column = static_cast<int>(end.column) + 1;
    symbols_.push_back(std::move(sym));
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
        if (ts_node_is_null(id)) continue;
        std::string_view name = node_text(id);
        if (name.empty()) continue;
        TSPoint start = ts_node_start_point(id);
        TSPoint end = ts_node_end_point(id);
        Symbol sym;
        sym.name = std::string(name);
        sym.type = SymbolType::Variable;
        sym.file_id = file_id_;
        sym.line = static_cast<int>(start.row) + 1;
        sym.column = static_cast<int>(start.column) + 1;
        sym.end_line = static_cast<int>(end.row) + 1;
        sym.end_column = static_cast<int>(end.column) + 1;
        symbols_.push_back(std::move(sym));
    }
}

}  // namespace lci::parser
