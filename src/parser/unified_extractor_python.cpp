#include <lci/parser/unified_extractor.h>

#include <tree_sitter/api.h>

#include <cstring>
#include <string>
#include <string_view>

#include "unified_extractor_internal.h"

// The part of UnifiedExtractor that serves Python and Cython only. The dispatch in
// process_symbol_node, process_reference_node and process_type_relationships
// calls it.

namespace lci::parser {

namespace {

bool is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

bool is_type_def_keyword(std::string_view w) {
    return w == "class" || w == "struct" || w == "union" || w == "enum" ||
           w == "cppclass" || w == "packed" || w == "fused";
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

// Whether `node` runs in the scope of a class, where its functions have bare
// names: a statement of its body, a decorator, a parameter's default value.
bool in_python_class_scope(TSNode node) {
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

}  // namespace

// Python `name = value`. A module-level (`X = 1`) or class-body (`Y = 2`)
// assignment declares data; inside a function body the same syntax is a local
// and must not be indexed as a module symbol: only `self.x = ...` declares
// there. At module and class level only a bare identifier target is a
// declaration, alone or in `a, b = ...`; `a.x = ...` and `a[i] = ...` are not
// (their left side is an attribute / subscript node).
void UnifiedExtractor::extract_python_assignment(TSNode node) {
    TSNode left = ts_node_child_by_field_name(
        node, "left", static_cast<uint32_t>(std::strlen("left")));
    if (ts_node_is_null(left)) {
        // tree-sitter-python leaves the target unnamed; the first named child
        // is the left-hand side.
        if (ts_node_named_child_count(node) == 0) return;
        left = ts_node_named_child(node, 0);
    }
    // Function/method body: a bare name is a local, not a top-level symbol.
    if (!scope_stack_.empty()) {
        const ScopeType enclosing = scope_stack_.back().scope_type;
        if (enclosing == ScopeType::Function ||
            enclosing == ScopeType::Method) {
            if (!python_members_.empty()) extract_python_self_attributes(left);
            return;
        }
    }

    const std::string_view left_type = get_node_type(left);
    if (left_type != "identifier" && left_type != "pattern_list" &&
        left_type != "tuple_pattern" && left_type != "list_pattern") {
        return;
    }

    extract_pattern_variables(left);
}

void UnifiedExtractor::extract_python_self_attributes(TSNode target) {
    const std::string_view type = get_node_type(target);
    if (type == "pattern_list" || type == "tuple_pattern" ||
        type == "list_pattern" || type == "list_splat_pattern") {
        const uint32_t count = ts_node_named_child_count(target);
        for (uint32_t i = 0; i < count; ++i) {
            extract_python_self_attributes(ts_node_named_child(target, i));
        }
        return;
    }
    if (type != "attribute" || node_text(field(target, "object")) != "self")
        return;
    const TSNode name = field(target, "attribute");
    if (!python_members_.back().insert(node_text(name)).second) return;
    add_declaration(name, name, SymbolType::Field);
    declared_names_.emplace(line_of(name), col_of(name));
}

absl::flat_hash_set<std::string_view> UnifiedExtractor::python_class_members(
    TSNode node) {
    absl::flat_hash_set<std::string_view> members;
    std::vector<TSNode> open{field(node, "body")};
    std::vector<TSNode> names;
    while (!open.empty()) {
        const TSNode at = open.back();
        open.pop_back();
        if (ts_node_is_null(at)) continue;
        const std::string_view type = get_node_type(at);
        if (type == "function_definition" || type == "class_definition") {
            members.insert(node_text(field(at, "name")));
        } else if (type == "assignment") {
            pattern_names(field(at, "left"), visit_depth_, names);
        } else if (type == "block" || type == "decorated_definition" ||
                   type.ends_with("_statement") || type.ends_with("_clause")) {
            const uint32_t count = ts_node_named_child_count(at);
            for (uint32_t i = 0; i < count; ++i) {
                open.push_back(ts_node_named_child(at, i));
            }
        }
    }
    for (TSNode name : names) members.insert(node_text(name));
    return members;
}

std::string_view UnifiedExtractor::python_docstring(TSNode node) {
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

// Recovers Cython callable definitions that tree-sitter-python cannot parse.
// `cpdef name(...)` / `cdef [ret] name(...)` degrade to an ERROR node under the
// Python grammar (the leading keyword is read as a stray identifier), so no
// function_definition is produced and the normal extractor path never fires.
// A light per-line scan recovers the function symbol directly. Cython class
// definitions (`cdef class Foo`) already recover as class_definition nodes and
// plain `def` bodies parse normally, so only cpdef/cdef *functions* need this.
void UnifiedExtractor::recover_cython_callables() {
    // Owned copies: views into symbols_ would dangle when it grows (short
    // names move with it).
    absl::flat_hash_set<std::pair<int, std::string>> seen;
    seen.reserve(symbols_.size());
    for (const Symbol& s : symbols_) seen.emplace(s.line, s.name);

    size_t pos = 0;
    int line_no = 0;
    while (pos <= content_.size()) {
        ++line_no;
        size_t eol = content_.find('\n', pos);
        std::string_view line =
            content_.substr(pos, eol == std::string_view::npos
                                     ? std::string_view::npos
                                     : eol - pos);
        pos = (eol == std::string_view::npos) ? content_.size() + 1 : eol + 1;

        // Skip indentation, record it for the symbol column.
        size_t indent = 0;
        while (indent < line.size() &&
               (line[indent] == ' ' || line[indent] == '\t'))
            ++indent;
        if (indent >= line.size() || line[indent] == '#') continue;

        // Match a leading `cpdef` / `cdef` / `def` keyword on a word boundary.
        // Plain `def` is included because tree-sitter's error recovery around a
        // preceding cpdef/cdef often collapses following `def` bodies into the
        // same ERROR node, so they never reach the grammar's function path.
        std::string_view rest = line.substr(indent);
        size_t kw_len = 0;
        if (rest.rfind("cpdef", 0) == 0)
            kw_len = 5;
        else if (rest.rfind("cdef", 0) == 0)
            kw_len = 4;
        else if (rest.rfind("def", 0) == 0)
            kw_len = 3;
        else
            continue;
        if (kw_len < rest.size() && is_ident_char(rest[kw_len])) continue;

        // The first word after the keyword may not introduce a type/aggregate
        // definition (those recover through the grammar as their own nodes).
        size_t after = kw_len;
        while (after < rest.size() &&
               (rest[after] == ' ' || rest[after] == '\t'))
            ++after;
        size_t word_end = after;
        while (word_end < rest.size() && is_ident_char(rest[word_end]))
            ++word_end;
        if (is_type_def_keyword(rest.substr(after, word_end - after))) continue;

        // The function name is the identifier immediately preceding the first
        // parameter-list `(`.
        size_t paren = rest.find('(', kw_len);
        if (paren == std::string_view::npos) continue;

        // An `=` before that paren means this is a typed assignment whose value
        // is a call, e.g. `cdef int n = _effective_n_threads()`, not a
        // definition. Reject so call sites are not mistaken for declarations.
        if (rest.substr(kw_len, paren - kw_len).find('=') !=
            std::string_view::npos)
            continue;
        size_t name_end = paren;
        while (name_end > kw_len &&
               (rest[name_end - 1] == ' ' || rest[name_end - 1] == '\t'))
            --name_end;
        size_t name_begin = name_end;
        while (name_begin > kw_len && is_ident_char(rest[name_begin - 1]))
            --name_begin;
        if (name_begin >= name_end) continue;

        const std::string_view name =
            rest.substr(name_begin, name_end - name_begin);
        if (!seen.emplace(line_no, std::string(name)).second) continue;
        const auto row = static_cast<uint32_t>(line_no - 1);
        add_symbol(name, SymbolType::Function,
                   {row, static_cast<uint32_t>(indent + name_begin)},
                   {row, static_cast<uint32_t>(indent + name_end)});
    }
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
