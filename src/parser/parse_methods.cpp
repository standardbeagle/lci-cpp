#include <lci/parser/parser.h>
#include "unified_extractor_internal.h"
#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>

namespace lci::parser {

// ---------------------------------------------------------------------------
// Language-specific parse dispatch methods.
//
// The UnifiedExtractor uses direct AST traversal (visit_node) rather than
// tree-sitter query compilation. This is functionally equivalent to the Go
// implementation's query-based approach but avoids the overhead of query
// pattern compilation. Each language's node types are matched in
// process_symbol_node and dispatched to the appropriate extract_* method.
//
// This file adds extraction methods for languages not fully covered by
// the core unified_extractor.cpp: Java, C#, PHP, Kotlin, Zig, Ruby.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Java extraction
// ---------------------------------------------------------------------------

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

void UnifiedExtractor::extract_java_import(TSNode node) {
    Import imp;
    imp.path = std::string(node_text(node));
    imp.file_id = file_id_;
    imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
    imports_.push_back(std::move(imp));
}

void UnifiedExtractor::extract_package_declaration(TSNode node) {
    Import imp;
    imp.path = std::string(node_text(node));
    imp.file_id = file_id_;
    imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
    imports_.push_back(std::move(imp));
}

// ---------------------------------------------------------------------------
// C# extraction
// ---------------------------------------------------------------------------

void UnifiedExtractor::extract_using_directive(TSNode node) {
    // C# using directive: extract the qualified name
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        std::string_view ct = get_node_type(child);
        if (ct == "qualified_name" || ct == "identifier") {
            Import imp;
            imp.path = std::string(node_text(child));
            imp.file_id = file_id_;
            imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
            imports_.push_back(std::move(imp));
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

// ---------------------------------------------------------------------------
// PHP extraction
// ---------------------------------------------------------------------------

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

void UnifiedExtractor::extract_php_use(TSNode node) {
    Import imp;
    imp.path = std::string(node_text(node));
    imp.file_id = file_id_;
    imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
    imports_.push_back(std::move(imp));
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

// ---------------------------------------------------------------------------
// Zig extraction
// ---------------------------------------------------------------------------

void UnifiedExtractor::extract_zig_import(TSNode node) {
    const uint32_t count = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_named_child(node, i);
        if (get_node_type(child) != "builtin_function") continue;

        TSNode builtin{};
        TSNode arguments{};
        const uint32_t child_count = ts_node_named_child_count(child);
        for (uint32_t j = 0; j < child_count; ++j) {
            TSNode part = ts_node_named_child(child, j);
            std::string_view part_type = get_node_type(part);
            if (part_type == "builtin_identifier") builtin = part;
            if (part_type == "arguments") arguments = part;
        }
        if (ts_node_is_null(builtin) || node_text(builtin) != "@import" ||
            ts_node_is_null(arguments) ||
            ts_node_named_child_count(arguments) == 0)
            continue;

        std::string_view literal = node_text(ts_node_named_child(arguments, 0));
        if (literal.size() < 2 || literal.front() != '"' ||
            literal.back() != '"')
            continue;

        Import import;
        import.path = std::string(literal.substr(1, literal.size() - 2));
        import.file_id = file_id_;
        import.line = static_cast<int>(ts_node_start_point(node).row) + 1;
        imports_.push_back(std::move(import));
        return;
    }
}

void UnifiedExtractor::extract_zig_struct(TSNode node) {
    // Zig structs are declared via variable_declaration:
    //   const MyStruct = struct { ... };
    // The identifier child holds the name, and a struct_declaration child
    // (or union_declaration) holds the body.
    std::string_view name;
    SymbolType symbol_type = SymbolType::Variable;

    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        std::string_view ct = get_node_type(child);
        if (ct == "identifier" && name.empty()) {
            name = node_text(child);
        } else if (ct == "struct_declaration" || ct == "union_declaration") {
            symbol_type = SymbolType::Struct;
        } else if (ct == "enum_declaration") {
            symbol_type = SymbolType::Enum;
        }
    }

    if (name.empty() || symbol_type == SymbolType::Variable) return;

    const TSPoint start = declaration_start(node);
    const TSPoint end = ts_node_end_point(node);
    add_block(name,
              symbol_type == SymbolType::Enum ? BlockType::Enum
                                              : BlockType::Struct,
              start, end);
    add_symbol(name, symbol_type, start, end);
}

// ---------------------------------------------------------------------------
// C/C++ additional extraction
// ---------------------------------------------------------------------------

void UnifiedExtractor::extract_preproc_include(TSNode node) {
    TSNode path_node = ts_node_child_by_field_name(
        node, "path", static_cast<uint32_t>(std::strlen("path")));
    if (ts_node_is_null(path_node)) return;

    std::string path(node_text(path_node));
    // Remove surrounding quotes and angle brackets
    if (path.size() >= 2) {
        char first = path.front();
        if (first == '"' || first == '\'' || first == '<') {
            path = path.substr(1, path.size() - 2);
        }
    }

    Import imp;
    imp.path = std::move(path);
    imp.file_id = file_id_;
    imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
    imports_.push_back(std::move(imp));
}

void UnifiedExtractor::extract_using_declaration(TSNode node) {
    Import imp;
    imp.path = std::string(node_text(node));
    imp.file_id = file_id_;
    imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
    imports_.push_back(std::move(imp));
}

// ---------------------------------------------------------------------------
// Rust import extraction
// ---------------------------------------------------------------------------

void UnifiedExtractor::extract_rust_use(TSNode node) {
    Import imp;
    imp.path = std::string(node_text(node));
    imp.file_id = file_id_;
    imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
    imports_.push_back(std::move(imp));
}

// ---------------------------------------------------------------------------
// Kotlin extraction
// ---------------------------------------------------------------------------

void UnifiedExtractor::extract_kotlin_import(TSNode node) {
    Import imp;
    imp.path = std::string(node_text(node));
    imp.file_id = file_id_;
    imp.line = static_cast<int>(ts_node_start_point(node).row) + 1;
    imports_.push_back(std::move(imp));
}

}  // namespace lci::parser
