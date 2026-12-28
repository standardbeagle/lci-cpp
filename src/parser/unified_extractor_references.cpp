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

bool is_cpp_type_declaration_name_context(TSNode node) {
    TSNode parent = ts_node_parent(node);
    if (ts_node_is_null(parent)) return false;

    std::string_view parent_type(ts_node_type(parent));
    return parent_type == "class_specifier" || parent_type == "struct_specifier" ||
           parent_type == "enum_specifier" ||
           parent_type == "namespace_definition";
}

// First named child of the given type, or a null node. Used to recover names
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

// Bare Python type from an annotation: strips quotes (string annotations),
// subscripts (List[Foo] -> List), and module qualifier (mod.Foo -> Foo).
std::string py_bare_type(std::string_view t) {
    while (!t.empty() && (t.front() == '"' || t.front() == '\'' || t.front() == ' '))
        t.remove_prefix(1);
    while (!t.empty() && (t.back() == '"' || t.back() == '\'' || t.back() == ' '))
        t.remove_suffix(1);
    if (auto b = t.find('['); b != std::string_view::npos) t = t.substr(0, b);
    if (auto d = t.rfind('.'); d != std::string_view::npos) t = t.substr(d + 1);
    while (!t.empty() && t.back() == ' ') t.remove_suffix(1);
    return std::string(t);
}

bool is_explicit_type_receiver(std::string_view text) {
    if (text.empty()) return false;
    size_t start = text.find_last_of(".:\\");
    if (start == std::string_view::npos)
        start = 0;
    else
        ++start;
    return start < text.size() && text[start] >= 'A' && text[start] <= 'Z';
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

}  // namespace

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
}

std::string UnifiedExtractor::enclosing_class_name() const {
    for (auto it = scope_stack_.rbegin(); it != scope_stack_.rend(); ++it) {
        if (it->scope_type == ScopeType::Class) return it->name;
    }
    return {};
}

// Seed the per-function local type env from the receiver (methods) and typed
// parameters. Cleared each function/method so types don't leak across funcs.
void UnifiedExtractor::seed_go_local_types(TSNode fn, bool is_method) {
    local_var_types_.clear();
    auto add_plist = [&](TSNode plist) {
        if (ts_node_is_null(plist)) return;
        uint32_t n = ts_node_named_child_count(plist);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode pd = ts_node_named_child(plist, i);
            const char* pt = ts_node_type(pd);
            if (!pt || std::string_view(pt) != "parameter_declaration") continue;
            TSNode ty = ts_node_child_by_field_name(pd, "type", 4);
            if (ts_node_is_null(ty)) continue;
            std::string tn = go_bare_type(node_text(ty));
            if (tn.empty()) continue;
            uint32_t cc = ts_node_named_child_count(pd);
            for (uint32_t j = 0; j < cc; ++j) {
                TSNode c = ts_node_named_child(pd, j);
                const char* ct = ts_node_type(c);
                if (ct && std::string_view(ct) == "identifier")
                    local_var_types_[std::string(node_text(c))] = tn;
            }
        }
    };
    if (is_method)
        add_plist(ts_node_child_by_field_name(fn, "receiver",
                                              static_cast<uint32_t>(8)));
    add_plist(ts_node_child_by_field_name(fn, "parameters",
                                          static_cast<uint32_t>(10)));
}

// Record `var x T` and `x := T{}` / `x := &T{}` into the local type env.
void UnifiedExtractor::record_go_local_var(TSNode decl) {
    const char* dt = ts_node_type(decl);
    std::string_view t(dt ? dt : "");
    if (t == "var_declaration") {
        uint32_t n = ts_node_named_child_count(decl);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode spec = ts_node_named_child(decl, i);
            TSNode ty = ts_node_child_by_field_name(spec, "type",
                                                    static_cast<uint32_t>(4));
            if (ts_node_is_null(ty)) continue;
            std::string tn = go_bare_type(node_text(ty));
            if (tn.empty()) continue;
            uint32_t cc = ts_node_named_child_count(spec);
            for (uint32_t j = 0; j < cc; ++j) {
                TSNode c = ts_node_named_child(spec, j);
                const char* ct = ts_node_type(c);
                if (ct && std::string_view(ct) == "identifier")
                    local_var_types_[std::string(node_text(c))] = tn;
            }
        }
    } else if (t == "short_var_declaration") {
        TSNode left = ts_node_child_by_field_name(decl, "left",
                                                  static_cast<uint32_t>(4));
        TSNode right = ts_node_child_by_field_name(decl, "right",
                                                   static_cast<uint32_t>(5));
        if (ts_node_is_null(left) || ts_node_is_null(right)) return;
        if (ts_node_named_child_count(left) != 1 ||
            ts_node_named_child_count(right) != 1)
            return;  // base case: single binding
        TSNode lid = ts_node_named_child(left, 0);
        TSNode rex = ts_node_named_child(right, 0);
        const char* lt = ts_node_type(lid);
        if (!lt || std::string_view(lt) != "identifier") return;
        const char* rt = ts_node_type(rex);
        std::string_view r(rt ? rt : "");
        if (r == "unary_expression") {  // &T{}
            TSNode op = ts_node_named_child(rex, 0);
            if (!ts_node_is_null(op)) {
                rex = op;
                rt = ts_node_type(rex);
                r = rt ? rt : "";
            }
        }
        if (r == "call_expression") {  // x := NewT() / pkg.NewT()
            // Type x by the return type of the called function, resolved
            // later via the "$ret" field-access chain. Plain-identifier
            // callee only (pkg.NewT would need the package's return table).
            TSNode fn = ts_node_child_by_field_name(rex, "function",
                                                    static_cast<uint32_t>(8));
            if (!ts_node_is_null(fn) &&
                std::string_view(ts_node_type(fn)) == "identifier") {
                local_var_types_[std::string(node_text(lid))] =
                    "$ret." + std::string(node_text(fn));
            }
            return;
        }
        if (r == "composite_literal") {  // T{...}
            TSNode ty = ts_node_child_by_field_name(rex, "type",
                                                    static_cast<uint32_t>(4));
            if (!ts_node_is_null(ty)) {
                std::string tn = go_bare_type(node_text(ty));
                if (!tn.empty())
                    local_var_types_[std::string(node_text(lid))] = tn;
            }
        }
    }
}

void UnifiedExtractor::process_go_reference(TSNode node,
                                            std::string_view node_type) {
    auto is_handled = [&](TSNode n) {
        return handled_nodes_.contains(reinterpret_cast<uintptr_t>(n.id));
    };

    // Maintain the local type env (SCIP base case). func_literal (closures)
    // deliberately does NOT clear — it inherits the enclosing function's types.
    if (node_type == "function_declaration") {
        seed_go_local_types(node, false);
        // Record the function's single return type under the reserved "$ret"
        // owner so `x := NewApp()` can infer x's type (return-type of NewApp)
        // and x.Method() resolves through the field-access chain. Handles
        // `func f() T`, `func f() *T`, and `func f() (*T, error)` (first).
        TSNode fname = ts_node_child_by_field_name(node, "name",
                                                   static_cast<uint32_t>(4));
        TSNode result = ts_node_child_by_field_name(node, "result",
                                                    static_cast<uint32_t>(6));
        if (!ts_node_is_null(fname) && !ts_node_is_null(result)) {
            TSNode ty = result;
            std::string_view rt(ts_node_type(result));
            if (rt == "parameter_list") {
                // (*T, error) -> the first parameter's type.
                for (uint32_t i = 0; i < ts_node_named_child_count(result);
                     ++i) {
                    TSNode p = ts_node_named_child(result, i);
                    if (std::string_view(ts_node_type(p)) == "parameter_declaration") {
                        TSNode pt = ts_node_child_by_field_name(
                            p, "type", static_cast<uint32_t>(4));
                        if (!ts_node_is_null(pt)) { ty = pt; break; }
                    }
                }
            }
            std::string bt = go_bare_type(node_text(ty));
            if (!bt.empty() && bt != "error")
                field_types_.push_back(
                    {"$ret", std::string(node_text(fname)), bt});
        }
        return;
    }
    if (node_type == "method_declaration") {
        seed_go_local_types(node, true);
        return;
    }
    if (node_type == "short_var_declaration" ||
        node_type == "var_declaration") {
        record_go_local_var(node);
        return;
    }

    if (node_type == "call_expression") {
        TSNode func = ts_node_child_by_field_name(
            node, "function",
            static_cast<uint32_t>(std::strlen("function")));
        if (ts_node_is_null(func)) return;

        // For a method / qualified call `x.M(...)` (or `pkg.F(...)`) the call
        // target is the method name M, not the whole `x.M` selector — and
        // create_reference names a ref by node text, so a Call ref on the
        // selector is named "x.M" and never resolves to the symbol M. Tag the
        // FIELD (M) as the Call so referenced_name == "M" resolves to the
        // method/function symbol and the call site shows up as a CALLER. Mark
        // the field handled so the selector_expression / field_identifier
        // branches below don't also emit a Usage ref for it (double-count, and
        // — the original bug — the only ref that resolved to M was that Usage,
        // which get_caller_names filters out, so methods had zero callers).
        const char* ftype = ts_node_type(func);
        if (ftype && std::string_view(ftype) == "selector_expression") {
            TSNode field = ts_node_child_by_field_name(
                func, "field", static_cast<uint32_t>(std::strlen("field")));
            if (!ts_node_is_null(field)) {
                handled_nodes_.insert(
                    reinterpret_cast<uintptr_t>(field.id));
                Reference cref =
                    create_call_reference(field, node);
                // Receiver-type qualification (SCIP base case): if the receiver
                // is a local identifier whose type we know, emit "Type.M" so the
                // resolver selects the exact method among same-named candidates.
                TSNode operand = ts_node_child_by_field_name(
                    func, "operand", static_cast<uint32_t>(7));
                if (!ts_node_is_null(operand)) {
                    bool qualified = false;
                    const char* ot = ts_node_type(operand);
                    if (ot && std::string_view(ot) == "identifier") {
                        auto it = local_var_types_.find(node_text(operand));
                        if (it != local_var_types_.end() &&
                            !it->second.empty()) {
                            cref.referenced_name =
                                it->second + "." +
                                std::string(node_text(field));
                            qualified = true;
                        }
                    } else if (ot &&
                               std::string_view(ot) == "selector_expression") {
                        // Field-access chain e.App.Method(): operand is the
                        // inner selector `e.App`. If e is a typed local, emit
                        // "EType.App.Method" so the resolver chains through
                        // EType's field App to its type, then Method.
                        TSNode inner_op = ts_node_child_by_field_name(
                            operand, "operand", static_cast<uint32_t>(7));
                        TSNode inner_fld = ts_node_child_by_field_name(
                            operand, "field", static_cast<uint32_t>(5));
                        if (!ts_node_is_null(inner_op) &&
                            !ts_node_is_null(inner_fld) &&
                            std::string_view(ts_node_type(inner_op)) ==
                                "identifier") {
                            auto it = local_var_types_.find(node_text(inner_op));
                            if (it != local_var_types_.end() &&
                                !it->second.empty()) {
                                cref.referenced_name =
                                    it->second + "." +
                                    std::string(node_text(inner_fld)) + "." +
                                    std::string(node_text(field));
                                qualified = true;
                            }
                        }
                    }
                    // Unknown operand (package alias, untyped var, chained
                    // expression): the receiver is not the current function's
                    // receiver (that one is in the local type env), so the
                    // call cannot be direct recursion and must not be guessed
                    // from the bare name. A plain-identifier operand is kept
                    // as a QUALIFIER (pkg.Func): resolution can match it
                    // against Go's package-directory name, and security
                    // sink matching needs the full spelling (exec.Command).
                    if (!qualified && !is_self_receiver(node_text(operand))) {
                        cref.foreign_receiver = true;
                        if (std::string_view(ts_node_type(operand)) ==
                            "identifier") {
                            cref.referenced_name =
                                std::string(node_text(operand)) + "." +
                                std::string(node_text(field));
                        }
                    }
                }
                references_.push_back(std::move(cref));
                return;
            }
        }
        // `func() {...}()` runs the literal where it stands: no name is called.
        TSNode callee = func;
        while (get_node_type(callee) == "parenthesized_expression" &&
               ts_node_named_child_count(callee) == 1) {
            callee = ts_node_named_child(callee, 0);
        }
        if (get_node_type(callee) == "func_literal") return;
        Reference cref = create_call_reference(func, node);
        cref.never_member =
            std::string_view(ts_node_type(func)) == "identifier";
        references_.push_back(std::move(cref));
    } else if (node_type == "selector_expression") {
        TSNode field = ts_node_child_by_field_name(
            node, "field", static_cast<uint32_t>(std::strlen("field")));
        if (!ts_node_is_null(field) && !is_handled(field)) {
            references_.push_back(
                create_reference(field, ReferenceType::Usage, RefStrength::Loose));
        }
    } else if (node_type == "type_identifier" ||
               node_type == "field_identifier") {
        if (!is_handled(node)) {
            Reference ref =
                create_reference(node, ReferenceType::Usage, RefStrength::Loose);
            // `Base` as a type is not the field that embedding Base declares.
            ref.type_position = node_type == "type_identifier";
            references_.push_back(std::move(ref));
        }
    } else if (node_type == "identifier") {
        // Function-value use: a bare identifier in a value position (a call
        // argument, an assignment/var RHS, a return, or a composite-literal
        // element) that names a function — the handler/callback registration
        // pattern (route(target), var fp = target). Emit a Usage ref so the
        // target shows callers and is not judged dead. Known locals are
        // skipped; resolution credits only real function symbols, so a bare
        // identifier that names nothing builds no edge.
        if (is_handled(node)) return;
        std::string_view id = node_text(node);
        if (id.empty() || local_var_types_.contains(id)) return;
        TSNode parent = ts_node_parent(node);
        if (ts_node_is_null(parent)) return;
        std::string_view pt = ts_node_type(parent);
        bool value_pos = pt == "argument_list" || pt == "expression_list" ||
                         pt == "return_statement" ||
                         pt == "literal_value" || pt == "keyed_element" ||
                         pt == "element";
        if (value_pos)
            references_.push_back(create_reference(node, ReferenceType::Usage,
                                                   RefStrength::Loose));
    }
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

// Whether `node` runs in the scope of a class, where its functions have bare
// names: a statement of its body, a decorator, a parameter's default value.
static bool in_python_class_scope(TSNode node) {
    for (TSNode child = node, up = ts_node_parent(node); !ts_node_is_null(up);
         child = up, up = ts_node_parent(up)) {
        const std::string_view type = ts_node_type(up);
        if (type == "class_definition") return true;
        if (type == "lambda") return false;
        if (type == "function_definition" &&
            std::string_view(ts_node_type(child)) == "block") {
            return false;
        }
    }
    return false;
}

void UnifiedExtractor::process_python_reference(TSNode node,
                                                std::string_view node_type) {
    auto is_handled = [&](TSNode n) {
        return handled_nodes_.contains(reinterpret_cast<uintptr_t>(n.id));
    };

    // Local type env (SCIP base case). Python uses only UNAMBIGUOUS type
    // sources: self/cls -> enclosing class, and annotated params/vars
    // (`x: T`). `x = Foo()` is intentionally skipped — constructor vs factory
    // call is syntactically identical in Python, so it would mis-type.
    if (node_type == "function_definition") {
        local_var_types_.clear();
        std::string cls = enclosing_class_name();
        if (!cls.empty()) {
            local_var_types_["self"] = cls;
            local_var_types_["cls"] = cls;
        }
        TSNode params = ts_node_child_by_field_name(
            node, "parameters", static_cast<uint32_t>(10));
        if (!ts_node_is_null(params)) {
            uint32_t n = ts_node_named_child_count(params);
            for (uint32_t i = 0; i < n; ++i) {
                TSNode p = ts_node_named_child(params, i);
                const char* pt = ts_node_type(p);
                if (!pt || std::string_view(pt) != "typed_parameter") continue;
                TSNode ty = ts_node_child_by_field_name(
                    p, "type", static_cast<uint32_t>(4));
                TSNode nm = ts_node_named_child(p, 0);
                if (!ts_node_is_null(ty) && !ts_node_is_null(nm)) {
                    std::string tn = py_bare_type(node_text(ty));
                    if (!tn.empty())
                        local_var_types_[std::string(node_text(nm))] = tn;
                }
            }
        }
        return;
    }
    if (node_type == "assignment") {
        TSNode ty = ts_node_child_by_field_name(node, "type",
                                                static_cast<uint32_t>(4));
        TSNode lhs = ts_node_child_by_field_name(node, "left",
                                                 static_cast<uint32_t>(4));
        if (!ts_node_is_null(ty) && !ts_node_is_null(lhs)) {
            const char* lt = ts_node_type(lhs);
            if (lt && std::string_view(lt) == "identifier") {
                std::string tn = py_bare_type(node_text(ty));
                if (!tn.empty())
                    local_var_types_[std::string(node_text(lhs))] = tn;
            }
        }
        return;
    }

    if (node_type == "call") {
        TSNode func = ts_node_child_by_field_name(
            node, "function",
            static_cast<uint32_t>(std::strlen("function")));
        if (ts_node_is_null(func)) return;
        // Method call obj.M(...): tag the attribute (method name) as the Call
        // (was a Call on the un-resolvable "obj.M" + a Usage on "M", so methods
        // had no callers). Qualify "Type.M" when obj's type is known.
        const char* ftype = ts_node_type(func);
        if (ftype && std::string_view(ftype) == "attribute") {
            TSNode attr = ts_node_child_by_field_name(
                func, "attribute", static_cast<uint32_t>(std::strlen("attribute")));
            if (!ts_node_is_null(attr)) {
                handled_nodes_.insert(reinterpret_cast<uintptr_t>(attr.id));
                Reference cref = create_call_reference(attr, node);
                TSNode obj = ts_node_child_by_field_name(
                    func, "object", static_cast<uint32_t>(6));
                if (!ts_node_is_null(obj)) {
                    auto recv = node_text(obj);
                    bool qualified = false;
                    const char* ot = ts_node_type(obj);
                    if (ot && std::string_view(ot) == "identifier") {
                        auto it = local_var_types_.find(recv);
                        if (it != local_var_types_.end() &&
                            !it->second.empty()) {
                            cref.referenced_name =
                                it->second + "." + std::string(node_text(attr));
                            qualified = true;
                        }
                    }
                    // super().__call__ / cfg.createContext-style calls: an
                    // unknown non-self receiver is never direct recursion
                    // and must not be name-guessed.
                    if (!qualified &&
                        is_declared_type_receiver(symbols_, recv)) {
                        cref.referenced_name = py_bare_type(recv) + "." +
                                               std::string(node_text(attr));
                        qualified = true;
                    }
                    if (!qualified && !is_self_receiver(recv))
                        cref.foreign_receiver = true;
                }
                references_.push_back(std::move(cref));
                return;
            }
        }
        Reference cref = create_call_reference(func, node);
        cref.never_member =
            std::string_view(ts_node_type(func)) == "identifier" &&
            (enclosing_class_name().empty() || !in_python_class_scope(node));
        references_.push_back(std::move(cref));
    } else if (node_type == "attribute") {
        TSNode attr = ts_node_child_by_field_name(
            node, "attribute",
            static_cast<uint32_t>(std::strlen("attribute")));
        if (!ts_node_is_null(attr) && !is_handled(attr)) {
            references_.push_back(
                create_reference(attr, ReferenceType::Usage, RefStrength::Loose));
        }
    } else if (node_type == "identifier") {
        if (!is_handled(node)) {
            references_.push_back(
                create_reference(node, ReferenceType::Usage, RefStrength::Loose));
        }
    }
}

// Shared by the class-based-language handlers below: emit a Call ref on the
// method-name node, qualified to "Type.M" when the receiver's type is known
// (receiver text resolved through local_var_types_, e.g. `this`/`self` or a
// typed local). Unknown receivers degrade to the bare method name.
namespace {
void qualify_and_push(std::vector<Reference>& out, Reference cref,
                      const absl::flat_hash_map<std::string, std::string>& env,
                      const std::vector<Symbol>& symbols,
                      std::string_view recv_text, std::string_view method_text) {
    auto it = env.find(recv_text);
    if (it != env.end() && !it->second.empty()) {
        cref.referenced_name =
            it->second + "." + std::string(method_text);
    } else if (is_declared_type_receiver(symbols, recv_text)) {
        cref.referenced_name = explicit_receiver_type(recv_text) + "." +
                               std::string(method_text);
    } else if (!is_self_receiver(recv_text)) {
        // Explicit receiver of unknown type: never direct recursion, and
        // resolution must not guess a target from the bare name alone.
        cref.foreign_receiver = true;
    }
    out.push_back(std::move(cref));
}
}  // namespace

void UnifiedExtractor::process_java_reference(TSNode node,
                                              std::string_view node_type) {
    // Local type env: this -> enclosing class; typed params; `T x` /
    // `T x = new T()` locals (the declared type is authoritative either way).
    if (node_type == "method_declaration" ||
        node_type == "constructor_declaration") {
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
        return;
    }
    if (node_type == "local_variable_declaration") {
        TSNode ty = ts_node_child_by_field_name(node, "type",
                                                static_cast<uint32_t>(4));
        TSNode dcl = ts_node_child_by_field_name(node, "declarator",
                                                 static_cast<uint32_t>(10));
        if (!ts_node_is_null(ty) && !ts_node_is_null(dcl)) {
            TSNode nm = ts_node_child_by_field_name(dcl, "name",
                                                    static_cast<uint32_t>(4));
            if (!ts_node_is_null(nm)) {
                std::string tn = js_bare_type(node_text(ty));
                if (!tn.empty())
                    local_var_types_[std::string(node_text(nm))] = tn;
            }
        }
        return;
    }

    if (node_type == "object_creation_expression") {
        TSNode type = ts_node_child_by_field_name(
            node, "type", static_cast<uint32_t>(4));
        if (!ts_node_is_null(type)) {
            std::string owner = js_bare_type(node_text(type));
            Reference cref = create_call_reference(type, node);
            cref.referenced_name = owner + "." + owner;
            references_.push_back(std::move(cref));
        }
    } else if (node_type == "method_invocation") {
        TSNode name = ts_node_child_by_field_name(node, "name",
                                                  static_cast<uint32_t>(4));
        if (ts_node_is_null(name)) return;
        Reference cref =
            create_call_reference(name, node);
        TSNode obj = ts_node_child_by_field_name(node, "object",
                                                 static_cast<uint32_t>(6));
        std::string_view recv = ts_node_is_null(obj) ? std::string_view("this")
                                                      : node_text(obj);
        qualify_and_push(references_, std::move(cref), local_var_types_, symbols_,
                         recv, node_text(name));
    }
}

void UnifiedExtractor::process_csharp_reference(TSNode node,
                                                std::string_view node_type) {
    if (node_type == "method_declaration" ||
        node_type == "constructor_declaration") {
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
        return;
    }
    if (node_type == "variable_declaration") {
        // `T x = ...;` — the declared type is authoritative; for `var x = new
        // T()` fall to the object_creation type on the declarator value.
        TSNode ty = ts_node_child_by_field_name(node, "type",
                                                static_cast<uint32_t>(4));
        if (ts_node_is_null(ty)) return;
        std::string tn = js_bare_type(node_text(ty));
        bool is_var = (node_text(ty) == "var");
        uint32_t n = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode d = ts_node_named_child(node, i);
            if (std::string_view(ts_node_type(d)) != "variable_declarator")
                continue;
            TSNode nm = ts_node_child_by_field_name(d, "name",
                                                    static_cast<uint32_t>(4));
            if (ts_node_is_null(nm)) nm = ts_node_named_child(d, 0);
            if (ts_node_is_null(nm)) continue;
            std::string vt = tn;
            if (is_var) {
                vt.clear();
                uint32_t dc = ts_node_named_child_count(d);
                for (uint32_t k = 0; k < dc; ++k) {
                    TSNode v = ts_node_named_child(d, k);
                    if (std::string_view(ts_node_type(v)) ==
                        "object_creation_expression") {
                        TSNode ot = ts_node_child_by_field_name(
                            v, "type", static_cast<uint32_t>(4));
                        if (!ts_node_is_null(ot)) vt = js_bare_type(node_text(ot));
                    }
                }
            }
            if (!vt.empty())
                local_var_types_[std::string(node_text(nm))] = vt;
        }
        return;
    }

    if (node_type == "object_creation_expression") {
        TSNode type = ts_node_child_by_field_name(
            node, "type", static_cast<uint32_t>(4));
        if (!ts_node_is_null(type)) {
            std::string owner = js_bare_type(node_text(type));
            Reference cref = create_call_reference(type, node);
            cref.referenced_name = owner + "." + owner;
            references_.push_back(std::move(cref));
        }
    } else if (node_type == "invocation_expression") {
        TSNode func = ts_node_child_by_field_name(node, "function",
                                                  static_cast<uint32_t>(8));
        if (ts_node_is_null(func)) return;
        if (std::string_view(ts_node_type(func)) == "member_access_expression") {
            TSNode nm = ts_node_child_by_field_name(func, "name",
                                                    static_cast<uint32_t>(4));
            TSNode ex = ts_node_child_by_field_name(func, "expression",
                                                    static_cast<uint32_t>(10));
            if (ts_node_is_null(nm)) return;
            Reference cref =
                create_call_reference(nm, node);
            std::string_view recv =
                ts_node_is_null(ex) ? std::string_view("this") : node_text(ex);
            qualify_and_push(references_, std::move(cref), local_var_types_,
                             symbols_, recv, node_text(nm));
        } else if (std::string_view(ts_node_type(func)) == "identifier") {
            qualify_and_push(
                references_,
                create_call_reference(func, node),
                local_var_types_, symbols_, "this", node_text(func));
        }
    }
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
            qualify_and_push(references_, std::move(cref), local_var_types_,
                             symbols_, recv, node_text(fld));
        } else if (std::string_view(ts_node_type(func)) == "identifier") {
            references_.push_back(
                create_call_reference(func, node));
        }
    }
}

void UnifiedExtractor::process_php_reference(TSNode node,
                                             std::string_view node_type) {
    // $this -> enclosing class; `$x = new T()` locals (keys keep the `$`).
    if (node_type == "method_declaration" ||
        node_type == "function_definition") {
        local_var_types_.clear();
        std::string cls = enclosing_class_name();
        if (!cls.empty()) local_var_types_["$this"] = cls;
        return;
    }
    if (node_type == "assignment_expression") {
        TSNode lhs = ts_node_child_by_field_name(node, "left",
                                                 static_cast<uint32_t>(4));
        TSNode rhs = ts_node_child_by_field_name(node, "right",
                                                 static_cast<uint32_t>(5));
        if (!ts_node_is_null(lhs) && !ts_node_is_null(rhs) &&
            std::string_view(ts_node_type(lhs)) == "variable_name" &&
            std::string_view(ts_node_type(rhs)) == "object_creation_expression") {
            // `new T(...)`: the first `name`/`qualified_name` child is the type.
            uint32_t n = ts_node_named_child_count(rhs);
            for (uint32_t i = 0; i < n; ++i) {
                TSNode c = ts_node_named_child(rhs, i);
                std::string_view ct(ts_node_type(c));
                if (ct == "name" || ct == "qualified_name") {
                    local_var_types_[std::string(node_text(lhs))] =
                        go_bare_type(node_text(c));
                    break;
                }
            }
        }
        return;
    }

    if (node_type == "object_creation_expression") {
        uint32_t n = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode type = ts_node_named_child(node, i);
            std::string_view tt(ts_node_type(type));
            if (tt != "name" && tt != "qualified_name") continue;
            Reference cref = create_call_reference(type, node);
            cref.referenced_name = go_bare_type(node_text(type)) +
                                   ".__construct";
            references_.push_back(std::move(cref));
            break;
        }
    } else if (node_type == "member_call_expression" ||
        node_type == "nullsafe_member_call_expression") {
        TSNode obj = ts_node_child_by_field_name(node, "object",
                                                 static_cast<uint32_t>(6));
        TSNode nm = ts_node_child_by_field_name(node, "name",
                                                static_cast<uint32_t>(4));
        if (ts_node_is_null(nm)) return;
        Reference cref =
            create_call_reference(nm, node);
        std::string_view recv =
            ts_node_is_null(obj) ? std::string_view() : node_text(obj);
        qualify_and_push(references_, std::move(cref), local_var_types_, symbols_,
                         recv, node_text(nm));
    } else if (node_type == "scoped_call_expression") {
        // `self::m()` / `static::m()` / `ClassName::m()` / `parent::m()`.
        // These previously emitted NO call reference at all, so PHP static
        // recursion never formed an edge (2026-08-26 re-panel finding).
        TSNode scope = ts_node_child_by_field_name(node, "scope",
                                                   static_cast<uint32_t>(5));
        TSNode nm = ts_node_child_by_field_name(node, "name",
                                               static_cast<uint32_t>(4));
        if (ts_node_is_null(nm)) return;
        Reference cref =
            create_call_reference(nm, node);
        std::string_view sc =
            ts_node_is_null(scope) ? std::string_view() : node_text(scope);
        if (sc == "self" || sc == "static") {
            // The current class: qualify when known so same-named methods on
            // other classes cannot capture the edge; recursion stays linkable.
            std::string cls = enclosing_class_name();
            if (!cls.empty())
                cref.referenced_name = cls + "." + std::string(node_text(nm));
        } else if (sc == "parent") {
            // A different class of unknown identity here: never direct
            // recursion, and not a bare-name guess either.
            cref.foreign_receiver = true;
        } else if (!sc.empty()) {
            // Explicit class: receiver-type-qualified; the resolver degrades
            // to the bare name when the type is not indexed. A class other
            // than the enclosing one is a foreign receiver — without the
            // flag, Psr7\Utils::modifyRequest inside
            // RedirectMiddleware::modifyRequest fell back to a bare-name
            // self-match and reported fake recursion.
            std::string cls = go_bare_type(sc);
            cref.referenced_name = cls + "." + std::string(node_text(nm));
            if (cls != enclosing_class_name()) cref.foreign_receiver = true;
        }
        references_.push_back(std::move(cref));
    } else if (node_type == "function_call_expression") {
        TSNode func = ts_node_child_by_field_name(node, "function",
                                                  static_cast<uint32_t>(8));
        if (!ts_node_is_null(func) &&
            std::string_view(ts_node_type(func)) == "name") {
            references_.push_back(
                create_call_reference(func, node));
        }
    }
}

void UnifiedExtractor::process_kotlin_reference(TSNode node,
                                                std::string_view node_type) {
    // Kotlin's grammar is largely fieldless; navigate by ordered children.
    if (node_type == "class_declaration") {
        // Fresh property env per class; harvest primary-constructor
        // parameters (`class Pump(private val engine: Engine)`) — they are
        // properties whose receivers must qualify inside every method.
        kotlin_property_types_.clear();
        uint32_t n = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode c = ts_node_named_child(node, i);
            if (std::string_view(ts_node_type(c)) != "primary_constructor")
                continue;
            uint32_t pc = ts_node_named_child_count(c);
            for (uint32_t k = 0; k < pc; ++k) {
                TSNode p = ts_node_named_child(c, k);
                if (std::string_view(ts_node_type(p)) != "class_parameter")
                    continue;
                std::string_view pname;
                std::string ptype;
                uint32_t pn = ts_node_named_child_count(p);
                for (uint32_t j = 0; j < pn; ++j) {
                    TSNode cc = ts_node_named_child(p, j);
                    std::string_view ct(ts_node_type(cc));
                    if (ct == "simple_identifier" && pname.empty())
                        pname = node_text(cc);
                    else if (ct == "user_type")
                        ptype = js_bare_type(node_text(cc));
                }
                if (!pname.empty() && !ptype.empty())
                    kotlin_property_types_[std::string(pname)] = ptype;
            }
        }
        return;
    }
    if (node_type == "function_declaration") {
        local_var_types_.clear();
        std::string cls = enclosing_class_name();
        if (!cls.empty()) local_var_types_["this"] = cls;
        return;
    }
    if (node_type == "property_declaration") {
        // `val a: A` or `val a = A()`. The variable_declaration child holds the
        // name (+ optional user_type); a call_expression sibling yields the
        // constructed type for `= A()`.
        TSNode vd{};
        uint32_t n = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode c = ts_node_named_child(node, i);
            if (std::string_view(ts_node_type(c)) == "variable_declaration") {
                vd = c;
                break;
            }
        }
        if (ts_node_is_null(vd)) return;
        std::string_view name;
        std::string type;
        uint32_t vc = ts_node_named_child_count(vd);
        for (uint32_t i = 0; i < vc; ++i) {
            TSNode c = ts_node_named_child(vd, i);
            std::string_view ct(ts_node_type(c));
            if (ct == "simple_identifier" && name.empty())
                name = node_text(c);
            else if (ct == "user_type")
                type = js_bare_type(node_text(c));
        }
        if (type.empty()) {
            for (uint32_t i = 0; i < n; ++i) {
                TSNode c = ts_node_named_child(node, i);
                if (std::string_view(ts_node_type(c)) == "call_expression") {
                    TSNode callee = ts_node_named_child(c, 0);
                    if (!ts_node_is_null(callee) &&
                        std::string_view(ts_node_type(callee)) ==
                            "simple_identifier")
                        type = std::string(node_text(callee));
                }
            }
        }
        if (!name.empty() && !type.empty()) {
            local_var_types_[std::string(name)] = type;
            // Class-body property: keep the type across the class's methods.
            kotlin_property_types_[std::string(name)] = type;
        }
        return;
    }

    if (node_type == "call_expression") {
        TSNode first = ts_node_named_child(node, 0);
        if (ts_node_is_null(first)) return;
        std::string_view ft(ts_node_type(first));
        if (ft == "navigation_expression") {
            // receiver . method  — first child is the receiver, then a
            // navigation_suffix whose simple_identifier is the method.
            TSNode recv = ts_node_named_child(first, 0);
            TSNode suffix{};
            uint32_t nc = ts_node_named_child_count(first);
            for (uint32_t i = 0; i < nc; ++i) {
                TSNode c = ts_node_named_child(first, i);
                if (std::string_view(ts_node_type(c)) == "navigation_suffix")
                    suffix = c;
            }
            if (ts_node_is_null(suffix)) return;
            TSNode m = ts_node_named_child(suffix, 0);
            if (ts_node_is_null(m)) return;
            Reference cref =
                create_call_reference(m, node);
            std::string_view rt =
                ts_node_is_null(recv) ? std::string_view() : node_text(recv);
            // Class-property receiver: the type survives across methods in
            // kotlin_property_types_ (local_var_types_ clears per function).
            if (!rt.empty() && !local_var_types_.contains(rt)) {
                auto pit = kotlin_property_types_.find(rt);
                if (pit != kotlin_property_types_.end() &&
                    !pit->second.empty()) {
                    cref.referenced_name =
                        pit->second + "." + std::string(node_text(m));
                    references_.push_back(std::move(cref));
                    return;
                }
            }
            if (is_declared_type_receiver(symbols_, rt)) {
                cref.referenced_name = js_bare_type(rt) + "." +
                                       std::string(node_text(m));
                references_.push_back(std::move(cref));
                return;
            }
            qualify_and_push(references_, std::move(cref), local_var_types_,
                             symbols_, rt, node_text(m));
        } else if (ft == "simple_identifier") {
            qualify_and_push(
                references_,
                create_call_reference(first, node),
                local_var_types_, symbols_, "this", node_text(first));
        }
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
        qualify_and_push(references_, std::move(cref), local_var_types_, symbols_,
                         rt, node_text(mm));
    }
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
            qualify_and_push(references_, std::move(cref), local_var_types_,
                             symbols_, node_text(obj), node_text(mem));
        } else if (std::string_view(ts_node_type(func)) == "identifier") {
            references_.push_back(
                create_call_reference(func, node));
        }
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
        node_type.ends_with("_elem") || node_type == "class") {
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
