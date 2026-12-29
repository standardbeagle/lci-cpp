#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <tuple>
#include <utility>

#include <absl/hash/hash.h>

#include <lci/core/callers_report.h>

#include "unified_extractor_internal.h"

namespace lci::parser {

namespace {

bool is_explicit_type_receiver(std::string_view text) {
    if (text.empty()) return false;
    size_t start = text.find_last_of(".:\\");
    if (start == std::string_view::npos)
        start = 0;
    else
        ++start;
    return start < text.size() && text[start] >= 'A' && text[start] <= 'Z';
}

}  // namespace

// Receiver spellings that mean "the current object" across the supported
// languages; a call through one of these can be direct recursion.
bool is_self_receiver(std::string_view recv) {
    // NOT super/base: a call through the parent class is delegation to a
    // DIFFERENT class's method, never direct recursion (fastapi's
    // `super().__call__` inside `__call__` reported as recursion).
    return recv.empty() || recv == "this" || recv == "self" ||
           recv == "cls" || recv == "$this" || recv == "Self" ||
           recv == "static" || recv == "me" || recv == "Me" ||
           recv == "*this" || recv == "(*this)";
}

// Bare Go type name from a decorated type token: "*chi.Mux"/"[]Mux" -> "Mux".
std::string go_bare_type(std::string_view t) {
    size_t i = 0;
    while (i < t.size() &&
           (t[i] == '*' || t[i] == '&' || t[i] == '[' || t[i] == ']'))
        ++i;
    t = t.substr(i);
    if (auto d = t.rfind('.'); d != std::string_view::npos) t = t.substr(d + 1);
    return std::string(t);
}

// Bare JS/TS type from an annotation/type node: strips ": ", generics
// (Foo<Bar> -> Foo), array suffix (Foo[] -> Foo), and qualifier (ns.Foo -> Foo).
std::string js_bare_type(std::string_view t) {
    while (!t.empty() && (t.front() == ':' || t.front() == ' '))
        t.remove_prefix(1);
    if (auto a = t.find('<'); a != std::string_view::npos) t = t.substr(0, a);
    if (auto b = t.find('['); b != std::string_view::npos) t = t.substr(0, b);
    while (!t.empty() && (t.back() == ' ')) t.remove_suffix(1);
    if (auto d = t.rfind('.'); d != std::string_view::npos) t = t.substr(d + 1);
    return std::string(t);
}

std::string explicit_receiver_type(std::string_view text) {
    size_t start = text.find_last_of(".:\\");
    if (start != std::string_view::npos) text.remove_prefix(start + 1);
    return std::string(text);
}

bool is_declared_type_receiver(const std::vector<Symbol>& symbols,
                               std::string_view text) {
    if (!is_explicit_type_receiver(text)) return false;
    const std::string name = explicit_receiver_type(text);
    for (const auto& symbol : symbols) {
        if (symbol.name != name) continue;
        switch (symbol.type) {
            case SymbolType::Class:
            case SymbolType::Interface:
            case SymbolType::Type:
            case SymbolType::Struct:
            case SymbolType::Enum:
            case SymbolType::Record:
            case SymbolType::Object:
            case SymbolType::Trait:
                return true;
            default:
                break;
        }
    }
    return false;
}

void UnifiedExtractor::process_reference_node(TSNode node,
                                              std::string_view node_type) {
    if (lang_ == LangId::Go) {
        process_go_reference(node, node_type);
    } else if (is_js_ts()) {
        process_js_reference(node, node_type);
    } else if (lang_ == LangId::Python) {
        process_python_reference(node, node_type);
    } else if (lang_ == LangId::Java) {
        process_java_reference(node, node_type);
    } else if (lang_ == LangId::CSharp) {
        process_csharp_reference(node, node_type);
    } else if (lang_ == LangId::Rust) {
        process_rust_reference(node, node_type);
    } else if (lang_ == LangId::PHP) {
        process_php_reference(node, node_type);
    } else if (lang_ == LangId::Kotlin) {
        process_kotlin_reference(node, node_type);
    } else if (lang_ == LangId::Ruby) {
        process_ruby_reference(node, node_type);
    } else if (lang_ == LangId::Zig) {
        process_zig_reference(node, node_type);
    } else if (family_ == LangFamily::kCFamily) {
        process_c_family_reference(node, node_type);
    }
}

// implements, extends, embeds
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

std::string UnifiedExtractor::enclosing_class_name() const {
    for (auto it = scope_stack_.rbegin(); it != scope_stack_.rend(); ++it) {
        if (it->scope_type == ScopeType::Class) return it->name;
    }
    return {};
}

// Shared by the handlers of the class-based languages: emit a Call ref on the
// method-name node, qualified to "Type.M" when the receiver's type is known
// (receiver text resolved through local_var_types_, e.g. `this`/`self` or a
// typed local). Unknown receivers degrade to the bare method name.
void UnifiedExtractor::add_qualified_call(Reference cref,
                                          std::string_view recv_text,
                                          std::string_view method_text) {
    auto it = local_var_types_.find(recv_text);
    if (it != local_var_types_.end() && !it->second.empty()) {
        cref.referenced_name = it->second + "." + std::string(method_text);
    } else if (is_declared_type_receiver(symbols_, recv_text)) {
        cref.referenced_name = explicit_receiver_type(recv_text) + "." +
                               std::string(method_text);
    } else if (!is_self_receiver(recv_text)) {
        // Explicit receiver of unknown type: never direct recursion, and
        // resolution must not guess a target from the bare name alone.
        cref.foreign_receiver = true;
    }
    references_.push_back(std::move(cref));
}

// Java and C#: this -> enclosing class; parameters `T x`.
void UnifiedExtractor::seed_method_types(TSNode node) {
    local_var_types_.clear();
    std::string cls = enclosing_class_name();
    if (!cls.empty()) local_var_types_["this"] = cls;
    TSNode params = ts_node_child_by_field_name(
        node, "parameters", static_cast<uint32_t>(10));
    if (!ts_node_is_null(params)) {
        uint32_t n = ts_node_named_child_count(params);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode p = ts_node_named_child(params, i);
            TSNode ty = ts_node_child_by_field_name(
                p, "type", static_cast<uint32_t>(4));
            TSNode nm = ts_node_child_by_field_name(
                p, "name", static_cast<uint32_t>(4));
            if (!ts_node_is_null(ty) && !ts_node_is_null(nm)) {
                std::string tn = js_bare_type(node_text(ty));
                if (!tn.empty())
                    local_var_types_[std::string(node_text(nm))] = tn;
            }
        }
    }
}

// Java and C#: `new T(...)` calls T.T.
void UnifiedExtractor::add_constructor_call(TSNode node) {
    TSNode type = ts_node_child_by_field_name(
        node, "type", static_cast<uint32_t>(4));
    if (!ts_node_is_null(type)) {
        std::string owner = js_bare_type(node_text(type));
        Reference cref = create_call_reference(type, node);
        cref.referenced_name = owner + "." + owner;
        references_.push_back(std::move(cref));
    }
}

// Counts the arguments at a call site: named children of the call node's
// argument container ("arguments" / "argument_list" / "value_arguments",
// Kotlin's call_suffix wrapper, Kotlin/Swift-style trailing lambdas), comments
// excluded. 255 when no container is found — arity then never influences
// resolution.
uint8_t UnifiedExtractor::call_argument_count(TSNode call_node) {
    if (ts_node_is_null(call_node)) return 255;
    auto count_container = [](TSNode container) -> int {
        int count = 0;
        uint32_t n = ts_node_named_child_count(container);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode c = ts_node_named_child(container, i);
            std::string_view t = ts_node_type(c);
            if (t == "comment" || t == "line_comment" || t == "block_comment")
                continue;
            ++count;
        }
        return count;
    };
    int total = -1;
    uint32_t n = ts_node_named_child_count(call_node);
    for (uint32_t i = 0; i < n; ++i) {
        TSNode c = ts_node_named_child(call_node, i);
        std::string_view t = ts_node_type(c);
        if (t == "arguments" || t == "argument_list" ||
            t == "value_arguments") {
            total = (total < 0 ? 0 : total) + count_container(c);
        } else if (t == "call_suffix") {
            // Kotlin: call_suffix wraps value_arguments and/or a trailing
            // annotated_lambda (one argument).
            uint32_t m = ts_node_named_child_count(c);
            for (uint32_t k = 0; k < m; ++k) {
                TSNode cc = ts_node_named_child(c, k);
                std::string_view ct = ts_node_type(cc);
                if (ct == "value_arguments") {
                    total = (total < 0 ? 0 : total) + count_container(cc);
                } else if (ct == "annotated_lambda" ||
                           ct == "lambda_literal") {
                    total = (total < 0 ? 0 : total) + 1;
                }
            }
        } else if (t == "annotated_lambda" || t == "lambda_literal") {
            total = (total < 0 ? 0 : total) + 1;
        }
    }
    if (total < 0) return 255;
    return static_cast<uint8_t>(total > 254 ? 254 : total);
}

bool UnifiedExtractor::named_outer_in_function(TSNode name) const {
    TSNode at = ts_node_parent(name);
    while (!ts_node_is_null(at) &&
           std::string_view(ts_node_type(at)) != "function_definition") {
        at = ts_node_parent(at);
    }
    if (ts_node_is_null(at)) return false;
    const TSNode body = ts_node_child_by_field_name(at, "body", 4);
    if (ts_node_is_null(body)) return false;
    const uint32_t n = ts_node_named_child_count(body);
    for (uint32_t i = 0; i < n; ++i) {
        const TSNode statement = ts_node_named_child(body, i);
        const std::string_view type = ts_node_type(statement);
        if (type != "global_statement" && type != "nonlocal_statement") continue;
        const uint32_t names = ts_node_named_child_count(statement);
        for (uint32_t k = 0; k < names; ++k) {
            if (node_text(ts_node_named_child(statement, k)) ==
                node_text(name)) {
                return true;
            }
        }
    }
    return false;
}

void UnifiedExtractor::note_declared_name(TSNode node,
                                          std::string_view node_type) {
    const auto note = [&](TSNode name) {
        // Python: an assignment to a `global` name uses the outer variable.
        if (outer_names_.contains(node_text(name)) &&
            named_outer_in_function(name)) {
            return;
        }
        const TSPoint at = ts_node_start_point(name);
        declared_names_.emplace(static_cast<int>(at.row) + 1,
                                static_cast<int>(at.column) + 1);
    };
    const auto note_field = [&](std::string_view field) {
        const TSNode name = ts_node_child_by_field_name(
            node, field.data(), static_cast<uint32_t>(field.size()));
        if (!ts_node_is_null(name)) note(name);
    };
    const auto note_targets = [&](std::string_view field) {
        const TSNode targets = ts_node_child_by_field_name(
            node, field.data(), static_cast<uint32_t>(field.size()));
        if (ts_node_is_null(targets)) return;
        std::vector<TSNode> names;
        pattern_names(targets, visit_depth_, names);
        for (TSNode name : names) note(name);
    };
    if (node_type.ends_with("_definition") ||
        node_type.ends_with("_declaration") || node_type.ends_with("_spec") ||
        node_type.ends_with("_declarator") || node_type.ends_with("_item") ||
        node_type.ends_with("_elem") || node_type.ends_with("_signature") ||
        node_type == "class") {
        note_field("name");
    }
    // `for _, x = range xs` assigns to an x that is declared elsewhere.
    const auto declares = [&] {
        const uint32_t n = ts_node_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            const TSNode child = ts_node_child(node, i);
            if (std::string_view(ts_node_type(child)) == ":=") return true;
        }
        return false;
    };
    if (lang_ == LangId::Go &&
        (node_type == "short_var_declaration" ||
         (node_type == "range_clause" && declares()))) {
        note_targets("left");
    } else if (family_ == LangFamily::kJsTs) {
        if (node_type == "variable_declarator") {
            note_targets("name");
        } else if (node_type == "for_in_statement" &&
                   !ts_node_is_null(ts_node_child_by_field_name(
                       node, "kind", 4))) {
            note_targets("left");
        }
    } else if (lang_ == LangId::Python) {
        if (node_type == "global_statement" ||
            node_type == "nonlocal_statement") {
            const uint32_t n = ts_node_named_child_count(node);
            for (uint32_t i = 0; i < n; ++i) {
                outer_names_.emplace(node_text(ts_node_named_child(node, i)));
            }
        } else if (node_type == "assignment") {
            note_targets("left");
        } else if (node_type == "keyword_argument") {
            // `f(size=1)` names a parameter of f, not a symbol `size` here.
            note_field("name");
        }
    }
}

void UnifiedExtractor::keep_one_reference_per_site() {
    // One name in the text is one reference. A Usage says the least about it:
    // it goes where the name declares, and where another reference (a call, a
    // base class) already stands for the same name in the same place. `new S()`
    // is two: a use of the type S and a call of its constructor.
    enum : uint8_t { kUsage = 1, kTypeUsage = 2, kCall = 4, kOther = 8 };
    const auto kind_of = [](const Reference& ref) -> uint8_t {
        if (ref.type == ReferenceType::Call) return kCall;
        if (ref.type != ReferenceType::Usage) return kOther;
        return ref.type_position ? kTypeUsage : kUsage;
    };
    const auto site_of = [](const Reference& ref) {
        return std::tuple<int, int, size_t>{
            ref.line, ref.column, absl::HashOf(last_name(ref.referenced_name))};
    };
    absl::flat_hash_map<std::tuple<int, int, size_t>, uint8_t> at_site;
    at_site.reserve(references_.size());
    for (const Reference& ref : references_) at_site[site_of(ref)] |= kind_of(ref);

    absl::flat_hash_set<std::tuple<int, int, size_t>> used;
    std::erase_if(references_, [&](const Reference& ref) {
        const uint8_t kind = kind_of(ref);
        if (kind == kCall || kind == kOther) return false;
        if (declared_names_.contains({ref.line, ref.column})) return true;
        const auto site = site_of(ref);
        const int more_telling =
            kind == kTypeUsage ? kOther : (kOther | kCall | kTypeUsage);
        return (at_site[site] & more_telling) != 0 || !used.insert(site).second;
    });
}

Reference UnifiedExtractor::create_call_reference(TSNode name_node,
                                                  TSNode call_node) {
    Reference ref =
        create_reference(name_node, ReferenceType::Call, RefStrength::Tight);
    ref.call_arg_count = call_argument_count(call_node);
    return ref;
}

Reference UnifiedExtractor::create_reference(TSNode node,
                                             ReferenceType ref_type,
                                             RefStrength strength) {
    TSPoint start = ts_node_start_point(node);

    Reference ref;
    ref.id = ref_id_++;
    ref.file_id = file_id_;
    ref.line = static_cast<int>(start.row) + 1;
    ref.column = static_cast<int>(start.column) + 1;
    ref.type = ref_type;
    ref.strength = strength;
    ref.referenced_name = std::string(node_text(node));
    return ref;
}

}  // namespace lci::parser
