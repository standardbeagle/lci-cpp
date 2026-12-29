#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves Go only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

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

        const Symbol* type =
            add_declaration(spec, name_node, sym_type, blk_type);
        if (type == nullptr) continue;
        // A copy: the methods of an interface are added to the same vector.
        const std::string name = type->name;

        // Go struct field types: record (StructName, field, bareType) so a
        // field-access method call (e.App.Method(), App is a field of e's
        // type) can resolve cross-file through the field's type.
        if (!ts_node_is_null(struct_node)) {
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
                            {name, std::string(node_text(fnm)), bt});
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
            iface_scope.name = name;
            iface_scope.start_line = line_of(spec);
            iface_scope.end_line =
                static_cast<int>(ts_node_end_point(spec).row) + 1;
            scopes_.push_back(std::move(iface_scope));

            uint32_t mc = ts_node_named_child_count(iface_node);
            for (uint32_t m = 0; m < mc; ++m) {
                TSNode elem = ts_node_named_child(iface_node, m);
                std::string_view et = get_node_type(elem);
                if (et != "method_elem" && et != "method_spec") continue;
                TSNode mn = ts_node_child_by_field_name(
                    elem, "name", static_cast<uint32_t>(4));
                if (ts_node_is_null(mn)) continue;
                Symbol& method =
                    add_symbol(node_text(mn), SymbolType::Method,
                               ts_node_start_point(elem), ts_node_end_point(elem));
                method.parameter_count = count_parameter_names(elem);
                method.declaration_only = true;
                method.abstract_method = true;
            }
        }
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
            add_symbol(node_text(sc), st, start, end);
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
    add_declaration(type, type, SymbolType::Field);
}

void UnifiedExtractor::extract_go_import(TSNode node) {
    TSNode path_node = ts_node_child_by_field_name(
        node, "path", static_cast<uint32_t>(std::strlen("path")));
    if (ts_node_is_null(path_node)) return;

    std::string_view path = node_text(path_node);
    // Remove surrounding quotes
    if (path.size() >= 2 && path.front() == '"') {
        path = path.substr(1, path.size() - 2);
    }
    add_import(path, node);
}

std::string_view UnifiedExtractor::extract_go_type_name(TSNode node) {
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        if (get_node_type(child) == "type_spec") {
            uint32_t spec_count = ts_node_child_count(child);
            for (uint32_t j = 0; j < spec_count; ++j) {
                TSNode spec_child = ts_node_child(child, j);
                if (get_node_type(spec_child) == "type_identifier") {
                    return node_text(spec_child);
                }
            }
        }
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

void UnifiedExtractor::process_go_type_relationships(
    TSNode node, std::string_view node_type) {
    if (node_type != "type_declaration") return;

    // Find the type_spec to get type name and underlying type
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode type_spec = ts_node_child(node, i);
        if (get_node_type(type_spec) != "type_spec") continue;

        std::string type_name;
        TSNode underlying{};
        bool has_underlying = false;

        uint32_t spec_count = ts_node_child_count(type_spec);
        for (uint32_t j = 0; j < spec_count; ++j) {
            TSNode child = ts_node_child(type_spec, j);
            std::string_view ct = get_node_type(child);
            if (ct == "type_identifier") {
                type_name = std::string(node_text(child));
            } else if (ct == "interface_type" || ct == "struct_type") {
                underlying = child;
                has_underlying = true;
            }
        }

        if (type_name.empty() || !has_underlying) continue;

        std::string_view underlying_type = get_node_type(underlying);

        if (underlying_type == "interface_type" ||
            underlying_type == "struct_type") {
            // Extract embedded types as references
            uint32_t ucount = ts_node_child_count(underlying);
            for (uint32_t k = 0; k < ucount; ++k) {
                TSNode member = ts_node_child(underlying, k);
                std::string_view mt = get_node_type(member);

                // Interface embedding: type_identifier children
                if (mt == "type_identifier") {
                    Reference ref = create_reference(
                        member, ReferenceType::Extends,
                        RefStrength::Tight);
                    ref.type_position = true;
                    references_.push_back(std::move(ref));
                }

                // Struct embedding: field_declaration with anonymous type
                if (mt == "field_declaration_list") {
                    uint32_t fcount = ts_node_child_count(member);
                    for (uint32_t f = 0; f < fcount; ++f) {
                        TSNode field = ts_node_child(member, f);
                        if (get_node_type(field) != "field_declaration") {
                            continue;
                        }
                        // Anonymous embed: only has type, no name
                        uint32_t fc = ts_node_child_count(field);
                        bool has_field_name = false;
                        TSNode embed_type{};
                        bool has_embed = false;
                        for (uint32_t g = 0; g < fc; ++g) {
                            TSNode fc_child = ts_node_child(field, g);
                            std::string_view fct = get_node_type(fc_child);
                            if (fct == "field_identifier") {
                                has_field_name = true;
                            } else if (fct == "type_identifier" ||
                                       fct == "qualified_type") {
                                embed_type = fc_child;
                                has_embed = true;
                            }
                        }
                        if (!has_field_name && has_embed) {
                            Reference ref = create_reference(
                                embed_type, ReferenceType::Extends,
                                RefStrength::Tight);
                            ref.type_position = true;
                            references_.push_back(std::move(ref));
                        }
                    }
                }
            }
        }
    }
}

}  // namespace lci::parser
