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

namespace {

// First named child of the given type, or a null node. Used to recover names
// from fieldless grammars (tree-sitter-kotlin exposes no `name` field).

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

// Recovers Cython callable definitions that tree-sitter-python cannot parse.
// `cpdef name(...)` / `cdef [ret] name(...)` degrade to an ERROR node under the
// Python grammar (the leading keyword is read as a stray identifier), so no
// function_definition is produced and the normal extractor path never fires.
// A light per-line scan recovers the function symbol directly. Cython class
// definitions (`cdef class Foo`) already recover as class_definition nodes and
// plain `def` bodies parse normally, so only cpdef/cdef *functions* need this.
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

bool is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

bool is_type_def_keyword(std::string_view w) {
    return w == "class" || w == "struct" || w == "union" || w == "enum" ||
           w == "cppclass" || w == "packed" || w == "fused";
}

std::vector<Symbol> scan_cython_callables(std::string_view content,
                                          FileID file_id) {
    std::vector<Symbol> out;
    size_t pos = 0;
    int line_no = 0;
    while (pos <= content.size()) {
        ++line_no;
        size_t eol = content.find('\n', pos);
        std::string_view line =
            content.substr(pos, eol == std::string_view::npos
                                     ? std::string_view::npos
                                     : eol - pos);
        pos = (eol == std::string_view::npos) ? content.size() + 1 : eol + 1;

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

        Symbol sym;
        sym.name = std::string(rest.substr(name_begin, name_end - name_begin));
        sym.type = SymbolType::Function;
        sym.file_id = file_id;
        sym.line = line_no;
        sym.column = static_cast<int>(indent + name_begin) + 1;
        sym.end_line = line_no;
        sym.end_column = static_cast<int>(indent + name_end) + 1;
        out.push_back(std::move(sym));
    }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// UnifiedExtractor: init / reset / extract
// ---------------------------------------------------------------------------

void UnifiedExtractor::init(std::string_view content, FileID file_id,
                            std::string_view ext, std::string_view path) {
    // One extractor may be reused across files (pool contract): every
    // per-file collection and traversal state resets here, not only in
    // reset(), or file N inherits file N-1's symbols/refs/type env.
    // Callers attach the side-effect sink AFTER init (pipeline, tests), so
    // reset()'s sink clear is safe here.
    reset();
    content_ = content;
    file_id_ = file_id;
    // Routing identity comes from the language_map table (case-insensitive;
    // .pyx/.pxd classify as Python, .mjs/.cjs as JavaScript, .hh/.hxx as
    // Cpp), so every downstream dispatch fires for the full alias set. The
    // real path is retained in path_ so extract() can still recognise
    // Cython for cpdef/cdef recovery.
    ext_ = ext;
    lang_ = language_info(ext).language;
    family_ = language_info(ext).family;
    path_ = path;
}

void UnifiedExtractor::reset() {
    content_ = {};
    file_id_ = 0;
    ext_ = {};
    path_ = {};
    lang_ = LangId::Unknown;
    family_ = LangFamily::kUnknown;

    symbols_.clear();
    blocks_.clear();
    imports_.clear();
    scopes_.clear();
    references_.clear();
    declared_names_.clear();
    outer_names_.clear();
    declarations_.clear();
    complexity_.clear();
    field_types_.clear();

    lines_.clear();
    lines_initialized_ = false;

    scope_stack_.clear();
    ref_id_ = 1;
    current_level_ = 0;
    in_import_context_ = false;
    in_trait_or_impl_body_ = false;
    visit_depth_ = 0;
    function_body_depth_ = 0;
    depth_limit_hit_ = false;

    complexity_stack_.clear();
    has_current_func_ = false;

    side_effects_ = nullptr;
    se_func_depth_ = 0;
    se_guard_depth_ = 0;
    se_branch_id_ = 0;

    handled_nodes_.clear();
    local_var_types_.clear();
    zig_module_aliases_.clear();
    kotlin_property_types_.clear();
}

void UnifiedExtractor::extract(TSTree* tree) {
    if (!tree) return;

    TSNode root = ts_tree_root_node(tree);
    if (ts_node_is_null(root)) return;

    // Suppression directives are per file; only the analysis pass pays for
    // the scan (the hot indexing path has no sink attached).
    if (side_effects_) {
        side_effects_->set_suppressions(parse_finding_suppressions(content_));
    }

    // Add file-level scope
    std::filesystem::path file_path(path_);
    ScopeInfo file_scope;
    file_scope.type = ScopeType::File;
    file_scope.name = file_path.filename().string();
    file_scope.full_path = std::string(path_);
    file_scope.start_line = 0;
    file_scope.end_line =
        static_cast<int>(ts_node_end_point(root).row) + 1;
    file_scope.level = 0;

    Language lang{};
    if (language_from_extension(ext_, lang)) {
        // language_map's table, not parser::to_string: verified identical
        // names for every parser-supported language, and it is the
        // canonical index-wide naming (see FileScanner::detect_language).
        file_scope.language_id = lang_;
    }
    scopes_.push_back(std::move(file_scope));

    // Add folder-level scope
    std::string dir = file_path.parent_path().string();
    if (!dir.empty() && dir != "." && dir != "/") {
        ScopeInfo folder_scope;
        folder_scope.type = ScopeType::Folder;
        folder_scope.name = file_path.parent_path().filename().string();
        folder_scope.full_path = dir;
        folder_scope.start_line = 0;
        folder_scope.end_line = 0;
        folder_scope.level = -1;
        scopes_.insert(scopes_.begin(), std::move(folder_scope));
    }

    current_level_ = 1;
    visit_node(root);
    keep_one_reference_per_site();

    // Cython recovery: cpdef/cdef functions produce ERROR nodes the tree walk
    // cannot turn into symbols. Detect Cython by the real path (ext_ has been
    // normalised to ".py") and recover them from a light source scan.
    if (path_.ends_with(".pyx") || path_.ends_with(".pxd")) {
        // One pass over existing symbols instead of an any_of scan per
        // recovered callable — large .pyx files made that quadratic. Keys
        // are owned copies: views into symbols_ would dangle when push_back
        // reallocates the vector (SSO names relocate on move).
        absl::flat_hash_set<std::pair<int, std::string>> seen;
        seen.reserve(symbols_.size());
        for (const Symbol& s : symbols_) {
            seen.emplace(s.line, s.name);
        }
        for (auto& sym : scan_cython_callables(content_, file_id_)) {
            if (seen.emplace(sym.line, sym.name).second) {
                symbols_.push_back(std::move(sym));
            }
        }
    }
}

ExtractionResults UnifiedExtractor::get_results() const {
    return {symbols_,     blocks_,       imports_,     scopes_,
            references_,  declarations_, complexity_, field_types_,
            depth_limit_hit_};
}

ExtractionResults UnifiedExtractor::take_results() {
    return {std::move(symbols_),      std::move(blocks_),
            std::move(imports_),      std::move(scopes_),
            std::move(references_),   std::move(declarations_),
            std::move(complexity_),   std::move(field_types_),
            depth_limit_hit_};
}

std::pair<std::string_view, std::string_view>
UnifiedExtractor::lookup_declaration(int line, int column) const {
    // Declarations are stored 0-based; callers pass 1-based coordinates.
    auto it = declarations_.find(PositionKey{line - 1, column - 1});
    if (it == declarations_.end()) return {{}, {}};
    return {it->second.signature, it->second.doc_comment};
}

// ---------------------------------------------------------------------------
// Core visitor
// ---------------------------------------------------------------------------

void UnifiedExtractor::visit_node(TSNode node) {
    if (ts_node_is_null(node)) return;

    // Recursion depth guard. Deep expression nesting (a 20k-term a+a+...
    // chain is a ~20k-deep binary tree) overflows the thread stack before
    // any extraction runs; prune the subtree, flag it in the results, and
    // log once per file — never silently.
    if (visit_depth_ >= kMaxVisitDepth) {
        if (!depth_limit_hit_) {
            depth_limit_hit_ = true;
            fprintf(stderr,
                    "lci: extractor depth guard (%d) exceeded in %.*s; "
                    "subtree pruned\n",
                    kMaxVisitDepth, static_cast<int>(path_.size()),
                    path_.data());
        }
        return;
    }
    ++visit_depth_;

    // get_node_type returns a view into tree-sitter's interned static
    // symbol table — stable for the lifetime of the parser/language.
    // No copy needed; the previous std::string here was a per-visit
    // heap alloc accommodating the prior (since-removed) vector cache.
    std::string_view node_type = get_node_type(node);

    // Local type env boundary: the per-language reference handlers clear and
    // re-seed local_var_types_ on function entry. Snapshot the enclosing env
    // here and restore it after the subtree, or a nested function/arrow/
    // closure clobbers the enclosing function's receiver types and every
    // later `param.method()` degrades to a bare name / foreign_receiver.
    const bool env_boundary = swaps_local_type_env(node_type);
    absl::flat_hash_map<std::string, std::string> saved_env;
    if (env_boundary) saved_env = local_var_types_;

    // Kotlin class_declaration clears the class-property env on entry
    // (process_kotlin_reference); a local class inside a method must not
    // erase the ENCLOSING class's property types for the rest of the file.
    const bool kotlin_prop_boundary =
        lang_ == LangId::Kotlin && node_type == "class_declaration";
    absl::flat_hash_map<std::string, std::string> saved_props;
    if (kotlin_prop_boundary) saved_props = kotlin_property_types_;

    // === COMPLEXITY TRACKING ===
    PositionKey func_key{};
    bool is_func = false;
    if (is_function_node(node_type)) {
        is_func = true;
        TSPoint start = function_start(node);
        func_key = {static_cast<int>(start.row) + 1,
                     static_cast<int>(start.column) + 1};
        complexity_stack_.push_back(1);  // base complexity = 1

        // Side-effect lifecycle: the outermost function takes the effects of
        // the functions written inside it. Each of those is read once more on
        // its own when the outermost is done, if it is a symbol: it has a
        // name, or it is a function literal of Go.
        if (side_effects_) {
            if (se_func_depth_ == 0) {
                begin_side_effects(node, node_type, /*enclosing_frame=*/-1);
            } else {
                if (node_type == "func_literal" ||
                    !extract_function_name(node, node_type).empty()) {
                    nested_functions_.push_back(
                        {node, side_effects_->current_frame()});
                }
                begin_inner_function(node, node_type);
            }
            ++se_func_depth_;
        }
    }

    if (!complexity_stack_.empty()) {
        count_complexity_point(node, node_type);
    }

    // === SYMBOL/BLOCK/IMPORT EXTRACTION ===
    const std::size_t first_symbol = symbols_.size();
    process_symbol_node(node, node_type);
    // Every kind of symbol carries its declared visibility, not only the
    // functions and methods whose extractors set it: a private field without
    // it counts as exported. Rust items keep what their extractor set.
    if (symbols_.size() > first_symbol && lang_ != LangId::Rust) {
        const SymbolVisibility declared = effective_visibility(node);
        if (declared != SymbolVisibility::Default) {
            for (std::size_t i = first_symbol; i < symbols_.size(); ++i) {
                if (symbols_[i].visibility == SymbolVisibility::Default)
                    symbols_[i].visibility = declared;
            }
        }
    }
    if (function_body_depth_ > 0) {
        for (std::size_t i = first_symbol; i < symbols_.size(); ++i) {
            const SymbolType type = symbols_[i].type;
            symbols_[i].is_local = type == SymbolType::Variable ||
                                   type == SymbolType::Constant;
        }
    }
    // After this node's own symbols: `const f = () => ...` is not inside f.
    const bool holds_locals = is_local_owner_node(node_type);
    if (holds_locals) ++function_body_depth_;

    // === SCOPE EXTRACTION ===
    ScopeStackEntry scope_entry;
    bool pushed_scope = process_scope_node(node, node_type, scope_entry);
    if (pushed_scope) {
        scope_stack_.push_back(scope_entry);
        current_level_++;
    }

    // === DECLARATION EXTRACTION ===
    process_declaration_node(node, node_type);

    // === REFERENCE EXTRACTION ===
    note_declared_name(node, node_type);
    process_reference_node(node, node_type);

    // === TYPE RELATIONSHIP EXTRACTION ===
    process_type_relationships(node, node_type);

    // === SIDE EFFECT EXTRACTION ===
    // Only when a sink is attached (mcp side-effect pass). Zero cost on the
    // hot indexing path where side_effects_ is null.
    if (side_effects_) {
        process_side_effect_node(node, node_type);
    }

    const SideEffectArm arm = enter_side_effect_arm(node, node_type);

    // Track import context
    bool was_import = in_import_context_;
    if (node_type == "import_statement") {
        in_import_context_ = true;
    }

    // Track trait/impl context (Rust)
    bool was_trait_impl = in_trait_or_impl_body_;
    if (node_type == "trait_item" || node_type == "impl_item") {
        in_trait_or_impl_body_ = true;
    }

    // === RECURSE INTO CHILDREN ===
    uint32_t child_count = ts_node_child_count(node);
    for (uint32_t i = 0; i < child_count; ++i) {
        visit_node(ts_node_child(node, i));
    }

    leave_side_effect_arm(arm);

    // Restore context flags
    if (node_type == "import_statement") {
        in_import_context_ = was_import;
    }
    if (node_type == "trait_item" || node_type == "impl_item") {
        in_trait_or_impl_body_ = was_trait_impl;
    }
    // Pop scope
    if (pushed_scope) {
        scope_stack_.pop_back();
        current_level_--;
    }

    // Finalize complexity for function exit
    if (is_func && !complexity_stack_.empty()) {
        int cx = complexity_stack_.back();
        complexity_stack_.pop_back();
        complexity_.push_back({func_key, cx});
    }

    // Close the side-effect context when the outermost tracked function exits.
    if (is_func && side_effects_ && se_func_depth_ > 0) {
        if (--se_func_depth_ == 0) {
            side_effects_->end_function();
            analyze_nested_functions();
        } else {
            side_effects_->inner_function_ends();
        }
    }

    // Restore the enclosing function's local type env (see entry snapshot).
    if (env_boundary) local_var_types_ = std::move(saved_env);
    if (kotlin_prop_boundary) kotlin_property_types_ = std::move(saved_props);

    if (holds_locals) --function_body_depth_;
    --visit_depth_;
}

// ---------------------------------------------------------------------------
// Node type caching
// ---------------------------------------------------------------------------

std::string_view UnifiedExtractor::get_node_type(TSNode node) {
    // ts_node_type returns a pointer into tree-sitter's interned, static
    // language-symbol table — stable for the lifetime of the parser.
    // No copy, no cache: just return the view. The prior cache
    // implementation linear-scanned a vector<NodeTypeEntry> on every
    // call AND copied each uncached type into a std::string (heap
    // alloc per uncached node) AND grew unbounded past the "max size"
    // gate — a single hot-path optimization undid all three.
    // perf record on BM_RealProjectIndexFastapi pinned get_node_type at
    // 20.36% of CPU before this fix.
    const char* raw = ts_node_type(node);
    return raw ? std::string_view(raw) : std::string_view{};
}

// ---------------------------------------------------------------------------
// Node classification helpers
// ---------------------------------------------------------------------------

bool UnifiedExtractor::swaps_local_type_env(std::string_view t) const {
    // Go closures (func_literal) inherit the enclosing function's env by
    // design — process_go_reference only seeds on function_declaration /
    // method_declaration, which cannot nest.
    if (lang_ == LangId::Go && t == "func_literal") return false;
    return is_function_node(t) || t == "singleton_method" ||
           t == "constructor_declaration";
}

bool UnifiedExtractor::is_function_node(std::string_view t) {
    return t == "function_declaration" || t == "function_definition" ||
           t == "function_item" || t == "method_definition" ||
           t == "method_declaration" || t == "method" ||
           t == "arrow_function" ||
           t == "function_expression" || t == "generator_function" ||
           t == "generator_function_declaration" || t == "func_literal" ||
           t == "constructor_definition";
}

// Nodes whose variables and constants are gone when they return. Wider than
// is_function_node, which leaves out the bodies that carry no name of their
// own in the call graph (constructors, accessors, lambdas).
bool UnifiedExtractor::is_local_owner_node(std::string_view t) {
    return is_function_node(t) || t == "singleton_method" ||
           t == "constructor_declaration" ||
           t == "compact_constructor_declaration" ||
           t == "secondary_constructor" || t == "destructor_declaration" ||
           t == "operator_declaration" ||
           t == "conversion_operator_declaration" ||
           t == "accessor_declaration" || t == "arrow_expression_clause" ||
           t == "local_function_statement" || t == "lambda_expression" ||
           t == "lambda" || t == "lambda_literal" ||
           t == "anonymous_method_expression" ||
           t == "anonymous_function" ||
           t == "anonymous_function_creation_expression" ||
           t == "closure_expression" || t == "getter" || t == "setter" ||
           t == "static_initializer" || t == "class_static_block" ||
           t == "anonymous_initializer";
}

bool UnifiedExtractor::is_loop_node(std::string_view t) {
    return t == "for_statement" || t == "for_range_statement" ||
           t == "for_in_statement" || t == "for_of_statement" ||
           t == "while_statement" || t == "do_while_statement" ||
           t == "do_statement" || t == "loop_expression" ||
           t == "while_expression" || t == "for_expression" ||
           t == "for_each_statement" || t == "enhanced_for_statement" ||
           t == "foreach_statement";
}

bool UnifiedExtractor::is_declaration_node(std::string_view t) {
    return t == "function_declaration" || t == "method_declaration" ||
           t == "function_definition" || t == "function_item" ||
           t == "method_definition" || t == "method" ||
           t == "singleton_method" ||
           t == "class_declaration" || t == "class_definition" ||
           t == "type_declaration" || t == "interface_declaration" ||
           t == "struct_declaration" || t == "enum_declaration" ||
           t == "const_declaration" || t == "var_declaration" ||
           t == "class_specifier" || t == "struct_specifier" ||
           t == "enum_specifier" || t == "struct_item" || t == "enum_item" ||
           t == "trait_item" || t == "union_item" || t == "type_item" ||
           t == "record_declaration" || t == "record_struct_declaration" ||
           t == "trait_declaration" || t == "object_declaration" ||
           t == "delegate_declaration" || t == "constructor_declaration" ||
           t == "property_declaration" || t == "type_alias_declaration" ||
           t == "alias_declaration";
}

std::string_view UnifiedExtractor::extract_function_name(
    TSNode node, std::string_view node_type) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (!ts_node_is_null(name_node)) {
        return node_text(name_node);
    }

    // C/C++ style: declarator -> declarator, peeling pointer/reference
    // wrappers (shared with the symbol path via cpp_function_declarator_name
    // so the side-effect function key equals the symbol name).
    TSNode decl = ts_node_child_by_field_name(
        node, "declarator", static_cast<uint32_t>(std::strlen("declarator")));
    if (!ts_node_is_null(decl)) {
        TSNode peeled = cpp_function_declarator_name(node);
        if (!ts_node_is_null(peeled)) {
            return node_text(peeled);
        }
    }

    // Kotlin: function_declaration has no `name` field — the first
    // simple_identifier child is the name.
    if (node_type == "function_declaration") {
        uint32_t n = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode c = ts_node_named_child(node, i);
            if (get_node_type(c) == "simple_identifier") {
                return node_text(c);
            }
        }
    }

    // Arrow functions assigned to variables
    if (node_type == "arrow_function" || node_type == "function_expression" ||
        node_type == "generator_function") {
        TSNode parent = ts_node_parent(node);
        if (!ts_node_is_null(parent) &&
            get_node_type(parent) == "variable_declarator") {
            TSNode n = ts_node_child_by_field_name(
                parent, "name",
                static_cast<uint32_t>(std::strlen("name")));
            if (!ts_node_is_null(n)) {
                return node_text(n);
            }
        }
    }

    return {};
}

// ---------------------------------------------------------------------------
// Content line splitting (lazy)
// ---------------------------------------------------------------------------

const std::vector<std::string_view>& UnifiedExtractor::get_lines() {
    if (lines_initialized_) return lines_;
    lines_initialized_ = true;

    if (content_.empty()) return lines_;

    std::size_t start = 0;
    for (std::size_t i = 0; i < content_.size(); ++i) {
        if (content_[i] == '\n') {
            lines_.push_back(content_.substr(start, i - start));
            start = i + 1;
        }
    }
    if (start < content_.size()) {
        lines_.push_back(content_.substr(start));
    }
    return lines_;
}

std::string UnifiedExtractor::build_full_qualified_name(
    std::string_view name) const {
    if (scope_stack_.empty()) return std::string(name);

    std::string result;
    for (const auto& entry : scope_stack_) {
        if (!entry.name.empty() && entry.name != "block") {
            if (!result.empty()) result += '.';
            result += entry.name;
        }
    }
    if (!result.empty()) result += '.';
    result += name;
    return result;
}

TSNode UnifiedExtractor::first_declaring_child(TSNode node) {
    bool after_attribute = false;
    const uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        const std::string_view type = get_node_type(child);
        if (type == "attribute_list" || type == "attribute_declaration" ||
            type == "annotation" || type == "marker_annotation" ||
            type == "decorator") {
            after_attribute = true;
            continue;
        }
        // Where C# has no rule for an `#if`, the parser makes it an error node.
        if (after_attribute &&
            (type.ends_with("comment") || type.starts_with("preproc_") ||
             (type == "ERROR" && node_text(child).starts_with('#')))) {
            continue;
        }
        if (type == "modifiers") {
            TSNode keyword = first_declaring_child(child);
            if (ts_node_is_null(keyword)) {
                after_attribute = true;
                continue;
            }
            return keyword;
        }
        return child;
    }
    return TSNode{};
}

TSPoint UnifiedExtractor::function_start(TSNode node) {
    const std::string_view type = get_node_type(node);
    if (type == "arrow_function" || type == "function_expression" ||
        type == "generator_function") {
        TSNode parent = ts_node_parent(node);
        if (!ts_node_is_null(parent) &&
            get_node_type(parent) == "variable_declarator") {
            return ts_node_start_point(parent);
        }
    }
    return declaration_start(node);
}

TSPoint UnifiedExtractor::declaration_start(TSNode node) {
    TSNode child = first_declaring_child(node);
    return ts_node_start_point(ts_node_is_null(child) ? node : child);
}

std::string_view UnifiedExtractor::node_text(TSNode node) const {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    if (start >= content_.size() || end > content_.size() || start >= end) {
        return {};
    }
    return content_.substr(start, end - start);
}

// ---------------------------------------------------------------------------
// Scope extraction
// ---------------------------------------------------------------------------

bool UnifiedExtractor::process_scope_node(TSNode node,
                                          std::string_view node_type,
                                          ScopeStackEntry& out) {
    ScopeType scope_type{};
    std::string name;

    if (node_type == "class_declaration" || node_type == "class_definition" ||
        node_type == "class") {
        scope_type = ScopeType::Class;
        TSNode n = ts_node_child_by_field_name(
            node, "name", static_cast<uint32_t>(std::strlen("name")));
        // Kotlin class_declaration is fieldless (type_identifier child).
        if (ts_node_is_null(n) && lang_ == LangId::Kotlin)
            n = first_named_child_typed(node, "type_identifier");
        if (!ts_node_is_null(n)) name = std::string(node_text(n));

    } else if (node_type == "object_declaration" &&
               lang_ == LangId::Kotlin) {
        scope_type = ScopeType::Class;
        TSNode n = first_named_child_typed(node, "type_identifier");
        if (!ts_node_is_null(n)) name = std::string(node_text(n));

    } else if (node_type == "record_declaration" ||
               (node_type == "struct_declaration" &&
                lang_ == LangId::CSharp)) {
        // C#/Java records and C# structs own their members like a class.
        // Class scope for both: enclosing_class_name() looks for that.
        scope_type = ScopeType::Class;
        TSNode n = ts_node_child_by_field_name(
            node, "name", static_cast<uint32_t>(std::strlen("name")));
        if (!ts_node_is_null(n)) name = std::string(node_text(n));

    } else if (node_type == "type_declaration") {
        scope_type = ScopeType::Class;
        name = std::string(extract_go_type_name(node));

    } else if (node_type == "variable_declaration" &&
               lang_ == LangId::Zig) {
        bool aggregate = false;
        uint32_t count = ts_node_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            TSNode child = ts_node_child(node, i);
            std::string_view child_type = get_node_type(child);
            if (child_type == "identifier" && name.empty())
                name = std::string(node_text(child));
            else if (child_type == "struct_declaration" ||
                     child_type == "union_declaration")
                aggregate = true;
        }
        if (!aggregate || name.empty()) return false;
        scope_type = ScopeType::Struct;

    } else if (node_type == "struct_specifier" ||
               node_type == "class_specifier" ||
               node_type == "union_specifier") {
        // C/C++ aggregate definition. Only a named specifier *with a body*
        // (field_declaration_list) opens a class scope — forward decls and
        // `struct A a;` uses carry no body and must not nest the surrounding
        // scope. Giving member methods a Class scope named after the aggregate
        // is what lets the resolver match a scope-typed `T.m` ref to the method
        // whose owning type is `T`. Fields are located by child iteration: the
        // grammar exposes `name` but the body has no stable field name here.
        std::string_view aggr_name;
        bool has_body = false;
        uint32_t cc = ts_node_child_count(node);
        for (uint32_t i = 0; i < cc; ++i) {
            TSNode c = ts_node_child(node, i);
            std::string_view ct(ts_node_type(c));
            if (ct == "type_identifier" && aggr_name.empty())
                aggr_name = node_text(c);
            else if (ct == "field_declaration_list")
                has_body = true;
        }
        if (!has_body || aggr_name.empty()) return false;
        scope_type = ScopeType::Class;
        name = std::string(aggr_name);

    } else if (node_type == "impl_item") {
        // Rust: `impl T { ... }`. Methods live in the impl block, and `self`
        // types to T, so the impl opens a Class scope named after the impl type
        // — giving each method an owning-type entry the resolver can match.
        TSNode ty = ts_node_child_by_field_name(node, "type",
                                                static_cast<uint32_t>(4));
        if (ts_node_is_null(ty)) return false;
        scope_type = ScopeType::Class;
        name = go_bare_type(node_text(ty));

    } else if (node_type == "struct_item") {
        // Rust struct definition (the type itself; methods are in impl_item).
        TSNode n = ts_node_child_by_field_name(node, "name",
                                               static_cast<uint32_t>(4));
        if (ts_node_is_null(n)) return false;
        scope_type = ScopeType::Class;
        name = std::string(node_text(n));

    } else if (lang_ == LangId::Zig &&
               node_type == "variable_declaration") {
        // Zig: `const A = struct { ... };`. The container is an initializer of a
        // variable_declaration; name the Class scope after the const identifier
        // so member fns get an owning-type entry. Plain vars (no struct/union
        // child) are left to fall through as non-scoping.
        std::string_view zname;
        bool is_container = false;
        uint32_t cc = ts_node_child_count(node);
        for (uint32_t i = 0; i < cc; ++i) {
            TSNode c = ts_node_child(node, i);
            std::string_view ct(ts_node_type(c));
            if (ct == "identifier" && zname.empty())
                zname = node_text(c);
            else if (ct == "struct_declaration" || ct == "union_declaration")
                is_container = true;
        }
        if (!is_container || zname.empty()) return false;
        scope_type = ScopeType::Class;
        name = std::string(zname);

    } else if (node_type == "function_declaration" ||
               node_type == "function_definition" ||
               node_type == "function_item") {
        TSNode parent = ts_node_parent(node);
        scope_type = node_type == "function_item" &&
                             !ts_node_is_null(parent) &&
                             get_node_type(parent) == "declaration_list" &&
                             !ts_node_is_null(ts_node_parent(parent)) &&
                             get_node_type(ts_node_parent(parent)) == "impl_item"
                         ? ScopeType::Method
                         : ScopeType::Function;
        name = std::string(extract_function_name(node, node_type));

    } else if (node_type == "method_definition" ||
               node_type == "method_declaration" ||
               node_type == "method") {
        scope_type = ScopeType::Method;
        TSNode n = ts_node_child_by_field_name(
            node, "name", static_cast<uint32_t>(std::strlen("name")));
        if (!ts_node_is_null(n)) name = std::string(node_text(n));

    } else if (node_type == "interface_declaration") {
        scope_type = ScopeType::Interface;
        TSNode n = ts_node_child_by_field_name(
            node, "name", static_cast<uint32_t>(std::strlen("name")));
        if (!ts_node_is_null(n)) name = std::string(node_text(n));

    } else if (node_type == "file_scoped_namespace_declaration") {
        // C# `namespace A.B;` has no closing brace: every later declaration
        // in the file belongs to it. The node's own span stops at the `;`,
        // so extend the scope to the last line of the file — otherwise the
        // members after it are attributed to the global scope.
        scope_type = ScopeType::Namespace;
        TSNode n = ts_node_child_by_field_name(
            node, "name", static_cast<uint32_t>(std::strlen("name")));
        if (!ts_node_is_null(n)) name = std::string(node_text(n));
        if (!name.empty()) {
            int start_line =
                static_cast<int>(declaration_start(node).row) + 1;
            int end_line = static_cast<int>(get_lines().size());
            if (end_line < start_line) end_line = start_line;

            ScopeInfo scope;
            scope.type = scope_type;
            scope.name = name;
            scope.full_path = build_full_qualified_name(name);
            scope.start_line = start_line;
            scope.end_line = end_line;
            scope.level = current_level_;
            scopes_.push_back(std::move(scope));

            out.scope_type = scope_type;
            out.name = name;
            out.start_line = start_line;
            out.end_line = end_line;
            return true;
        }
        return false;

    } else if (node_type == "block_statement" ||
               node_type == "compound_statement") {
        scope_type = ScopeType::Block;
        name = "block";

    } else {
        return false;
    }

    if (name.empty() && scope_type != ScopeType::Block) {
        return false;
    }

    int start_line = static_cast<int>(declaration_start(node).row) + 1;
    int end_line = static_cast<int>(ts_node_end_point(node).row) + 1;

    ScopeInfo scope;
    scope.type = scope_type;
    scope.name = name;
    scope.full_path = build_full_qualified_name(name);
    scope.start_line = start_line;
    scope.end_line = end_line;
    scope.level = current_level_;
    scopes_.push_back(std::move(scope));

    out.scope_type = scope_type;
    out.name = name;
    out.start_line = start_line;
    out.end_line = end_line;
    return true;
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

// ---------------------------------------------------------------------------
// Symbol / block / import extraction
// ---------------------------------------------------------------------------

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

    } else if (node_type == "macro_definition" && lang_ == LangId::Rust) {
        // macro_rules! name { ... } — the closest existing kind is Function;
        // no Macro variant exists in SymbolType.
        add_declaration(node, field(node, "name"), SymbolType::Function);

    } else if (node_type == "method_definition" ||
               node_type == "method_declaration" ||
               node_type == "method" || node_type == "singleton_method") {
        extract_method(node);

    } else if (node_type == "arrow_function" ||
               node_type == "function_expression" ||
               node_type == "generator_function") {
        TSNode parent = ts_node_parent(node);
        if (!ts_node_is_null(parent) &&
            get_node_type(parent) == "variable_declarator") {
            extract_arrow_function_dual(node, parent);
        }

    // === CLASSES ===
    } else if (node_type == "class_declaration" ||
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
        if (is_c_family()) extract_cpp_local_declaration(node);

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
            extract_python_import(node);
        } else {
            extract_js_import(node);
        }

    } else if (node_type == "import_from_statement") {
        extract_python_import(node);

    } else if (node_type == "import_spec") {
        extract_go_import(node, node_type);

    } else if (node_type == "import_declaration") {
        if (lang_ == LangId::Java) {
            extract_java_import(node);
        } else if (lang_ == LangId::Go) {
            extract_go_import(node, node_type);
        } else if (lang_ == LangId::Kotlin) {
            extract_kotlin_import(node);
        }

    } else if (node_type == "import_header" && lang_ == LangId::Kotlin) {
        extract_kotlin_import(node);

    } else if (node_type == "package_declaration") {
        extract_package_declaration(node);

    // === C/C++ IMPORTS ===
    } else if (node_type == "preproc_include") {
        extract_preproc_include(node);

    } else if (node_type == "using_declaration") {
        extract_using_declaration(node);

    // === C# IMPORTS ===
    } else if (node_type == "using_directive") {
        extract_using_directive(node);

    // === RUST IMPORTS ===
    } else if (node_type == "use_declaration") {
        extract_rust_use(node);

    // === PHP IMPORTS ===
    } else if (node_type == "namespace_use_declaration") {
        extract_php_use(node);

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

// ---------------------------------------------------------------------------
// Individual symbol extractors
// ---------------------------------------------------------------------------


}  // namespace lci::parser
