#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves Ruby only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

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

    add_declaration(left, left, SymbolType::Constant);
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
        add_symbol(name, SymbolType::Method, ts_node_start_point(arg),
                   ts_node_end_point(arg));
    }
}

void UnifiedExtractor::process_ruby_reference(TSNode node,
                                              std::string_view node_type) {
    // self -> enclosing class; `x = T.new` locals.
    if (node_type == "method" || node_type == "singleton_method") {
        local_var_types_.clear();
        std::string cls = enclosing_class_name();
        if (!cls.empty()) local_var_types_["self"] = cls;
        return;
    }
    if (node_type == "assignment") {
        TSNode lhs = ts_node_child_by_field_name(node, "left",
                                                 static_cast<uint32_t>(4));
        TSNode rhs = ts_node_child_by_field_name(node, "right",
                                                 static_cast<uint32_t>(5));
        if (!ts_node_is_null(lhs) && !ts_node_is_null(rhs) &&
            std::string_view(ts_node_type(lhs)) == "identifier" &&
            std::string_view(ts_node_type(rhs)) == "call") {
            // `T.new` — receiver is the class constant.
            TSNode rc = ts_node_child_by_field_name(rhs, "receiver",
                                                    static_cast<uint32_t>(8));
            TSNode mm = ts_node_child_by_field_name(rhs, "method",
                                                    static_cast<uint32_t>(6));
            if (!ts_node_is_null(rc) && !ts_node_is_null(mm) &&
                std::string_view(ts_node_type(rc)) == "constant" &&
                node_text(mm) == "new")
                local_var_types_[std::string(node_text(lhs))] =
                    std::string(node_text(rc));
        }
        return;
    }

    if (node_type == "call") {
        TSNode mm = ts_node_child_by_field_name(node, "method",
                                                static_cast<uint32_t>(6));
        if (ts_node_is_null(mm) ||
            std::string_view(ts_node_type(mm)) != "identifier")
            return;
        TSNode recv = ts_node_child_by_field_name(node, "receiver",
                                                  static_cast<uint32_t>(8));
        if (node_text(mm) == "new") {
            std::string owner;
            if (!ts_node_is_null(recv))
                owner = go_bare_type(node_text(recv));
            else
                owner = enclosing_class_name();
            if (!owner.empty()) {
                Reference cref = create_call_reference(mm, node);
                cref.referenced_name = owner + ".initialize";
                references_.push_back(std::move(cref));
            }
            return;
        }
        Reference cref =
            create_call_reference(mm, node);
        std::string_view rt =
            ts_node_is_null(recv) ? std::string_view("self") : node_text(recv);
        if (is_declared_type_receiver(symbols_, rt)) {
            cref.referenced_name = explicit_receiver_type(rt) + "." +
                                   std::string(node_text(mm));
            references_.push_back(std::move(cref));
            return;
        }
        add_qualified_call(std::move(cref), rt, node_text(mm));
    }
}

}  // namespace lci::parser
