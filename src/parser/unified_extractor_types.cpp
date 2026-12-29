#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>

namespace lci::parser {

// ---------------------------------------------------------------------------
// Type relationship extraction (implements, extends, embeds)
// ---------------------------------------------------------------------------

void UnifiedExtractor::process_type_relationships(
    TSNode node, std::string_view node_type) {
    if (lang_ == LangId::Go) {
        process_go_type_relationships(node, node_type);
    } else if (is_js_ts()) {
        process_js_type_relationships(node, node_type);
    } else if (lang_ == LangId::Python) {
        process_python_type_relationships(node, node_type);
    } else if (lang_ == LangId::PHP) {
        process_php_type_relationships(node, node_type);
    }
}

// ---------------------------------------------------------------------------
// PHP type relationships (extends, implements, trait use)
// ---------------------------------------------------------------------------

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

// ---------------------------------------------------------------------------
// Python type relationships
// ---------------------------------------------------------------------------

void UnifiedExtractor::process_python_type_relationships(
    TSNode node, std::string_view node_type) {
    if (node_type != "class_definition") return;

    // Python class inheritance: class Foo(Bar, Baz):
    TSNode superclasses = ts_node_child_by_field_name(
        node, "superclasses",
        static_cast<uint32_t>(std::strlen("superclasses")));
    if (ts_node_is_null(superclasses)) return;

    uint32_t count = ts_node_child_count(superclasses);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(superclasses, i);
        std::string_view ct = get_node_type(child);
        if (ct == "identifier" || ct == "attribute") {
            references_.push_back(create_reference(
                child, ReferenceType::Extends, RefStrength::Tight));
        }
    }
}

}  // namespace lci::parser
