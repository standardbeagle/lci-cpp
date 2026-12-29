#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves Zig only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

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

        add_import(literal.substr(1, literal.size() - 2), node);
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

void UnifiedExtractor::process_zig_reference(TSNode node,
                                             std::string_view node_type) {
    // Methods take an explicit `self: T` first param; `const a = T{}` locals.
    if (node_type == "function_declaration") {
        local_var_types_.clear();
        uint32_t n = ts_node_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode c = ts_node_child(node, i);
            if (std::string_view(ts_node_type(c)) != "parameters") continue;
            uint32_t pc = ts_node_named_child_count(c);
            for (uint32_t k = 0; k < pc; ++k) {
                TSNode p = ts_node_named_child(c, k);
                if (std::string_view(ts_node_type(p)) != "parameter") continue;
                TSNode nm = ts_node_child_by_field_name(
                    p, "name", static_cast<uint32_t>(4));
                TSNode ty = ts_node_child_by_field_name(
                    p, "type", static_cast<uint32_t>(4));
                if (!ts_node_is_null(nm) && !ts_node_is_null(ty)) {
                    std::string tn = go_bare_type(node_text(ty));
                    if (!tn.empty())
                        local_var_types_[std::string(node_text(nm))] = tn;
                }
            }
        }
        return;
    }
    if (node_type == "variable_declaration") {
        // `const m = @import("x.zig");` — m is an alias of FILE x: record the
        // stem so m.func() emits qualified "x.func" (import evidence; Zig
        // files are namespaces). External imports (`std`, package names
        // without .zig) record too — their stems match no indexed file, so
        // resolution correctly yields no edge instead of a guess.
        {
            std::string_view alias;
            std::string stem;
            uint32_t n = ts_node_child_count(node);
            for (uint32_t i = 0; i < n; ++i) {
                TSNode c = ts_node_child(node, i);
                std::string_view ct(ts_node_type(c));
                if (ct == "identifier" && alias.empty()) {
                    alias = node_text(c);
                } else if (ct == "builtin_function") {
                    TSNode bi{};
                    TSNode args{};
                    uint32_t m = ts_node_named_child_count(c);
                    for (uint32_t j = 0; j < m; ++j) {
                        TSNode cc = ts_node_named_child(c, j);
                        std::string_view cct(ts_node_type(cc));
                        if (cct == "builtin_identifier") bi = cc;
                        if (cct == "arguments") args = cc;
                    }
                    if (!ts_node_is_null(bi) && node_text(bi) == "@import" &&
                        !ts_node_is_null(args) &&
                        ts_node_named_child_count(args) > 0) {
                        std::string_view lit =
                            node_text(ts_node_named_child(args, 0));
                        // strip quotes, dirs, .zig
                        if (lit.size() >= 2 && lit.front() == '"')
                            lit = lit.substr(1, lit.size() - 2);
                        if (auto sl = lit.rfind('/');
                            sl != std::string_view::npos)
                            lit = lit.substr(sl + 1);
                        if (lit.size() > 4 &&
                            lit.substr(lit.size() - 4) == ".zig")
                            lit = lit.substr(0, lit.size() - 4);
                        stem = std::string(lit);
                    }
                }
            }
            if (!alias.empty() && !stem.empty()) {
                zig_module_aliases_[std::string(alias)] = stem;
                return;
            }
        }
        // `const a = T{};` — identifier name + a struct_initializer / call whose
        // leading identifier is the type.
        std::string_view name;
        std::string type;
        uint32_t n = ts_node_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode c = ts_node_child(node, i);
            std::string_view ct(ts_node_type(c));
            if (ct == "identifier" && name.empty()) {
                name = node_text(c);
            } else if (ct == "struct_initializer" || ct == "call_expression" ||
                       ct == "field_expression") {
                TSNode lead = ts_node_named_child(c, 0);
                if (!ts_node_is_null(lead) &&
                    std::string_view(ts_node_type(lead)) == "identifier")
                    type = std::string(node_text(lead));
            }
        }
        if (!name.empty() && !type.empty() && type != std::string(name))
            local_var_types_[std::string(name)] = type;
        return;
    }

    if (node_type == "call_expression") {
        TSNode func = ts_node_child_by_field_name(node, "function",
                                                  static_cast<uint32_t>(8));
        if (ts_node_is_null(func)) return;
        if (std::string_view(ts_node_type(func)) == "field_expression") {
            TSNode obj = ts_node_child_by_field_name(func, "object",
                                                     static_cast<uint32_t>(6));
            TSNode mem = ts_node_child_by_field_name(func, "member",
                                                     static_cast<uint32_t>(6));
            if (ts_node_is_null(mem)) return;
            Reference cref =
                create_call_reference(mem, node);
            if (!ts_node_is_null(obj) &&
                std::string_view(ts_node_type(obj)) == "identifier") {
                auto ai = zig_module_aliases_.find(node_text(obj));
                if (ai != zig_module_aliases_.end()) {
                    cref.referenced_name =
                        ai->second + "." + std::string(node_text(mem));
                    references_.push_back(std::move(cref));
                    return;
                }
            }
            if (ts_node_is_null(obj)) {
                // Decl literal (`try .initCapacity(...)`): the receiver type
                // is inferred from the annotation, which this extractor does
                // not track — usually a std container. An empty receiver must
                // not read as self: that turned these into bare-name calls
                // the unique-candidate fallback linked to any same-named
                // project symbol.
                cref.foreign_receiver = true;
                references_.push_back(std::move(cref));
                return;
            }
            add_qualified_call(std::move(cref), node_text(obj), node_text(mem));
        } else if (std::string_view(ts_node_type(func)) == "identifier") {
            references_.push_back(
                create_call_reference(func, node));
        }
    }
}

}  // namespace lci::parser
