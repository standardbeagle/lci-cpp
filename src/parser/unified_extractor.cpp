#include <lci/parser/parser.h>
#include <lci/parser/parser_pool.h>
#include "unified_extractor_internal.h"
#include <lci/parser/unified_extractor.h>

#include <algorithm>
#include <lci/analysis/finding_suppressions.h>

#include <lci/language_map.h>

#include <lci/analysis/side_effect_analyzer.h>

#include <absl/container/flat_hash_set.h>
#include <absl/strings/ascii.h>
#include <tree_sitter/api.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace lci::parser {

namespace {

// ---------------------------------------------------------------------------
// `#if` inside a declaration. The C, C++ and C# grammars read neither branch of
// it, and the declaration, or the whole class around it, becomes an error.
// ---------------------------------------------------------------------------

/// The text without its conditional directives and without every branch after
/// the first. What is left out is blank, so that the rest keeps its place.
struct FirstBranches {
    std::string text;
    /// By line, from 0: true in a branch after the first.
    std::vector<bool> other_branch;
    /// The lines of the conditional directives, from 0, in order.
    std::vector<uint32_t> directives;
};

/// The word after the `#` that starts the line; empty when none does.
std::string_view directive_word(std::string_view line) {
    constexpr std::string_view kBlank = " \t";
    std::size_t at = line.find_first_not_of(kBlank);
    if (at == std::string_view::npos || line[at] != '#') return {};
    at = line.find_first_not_of(kBlank, at + 1);
    if (at == std::string_view::npos) return {};
    std::size_t end = at;
    while (end < line.size() &&
           (absl::ascii_isalnum(static_cast<unsigned char>(line[end])) ||
            line[end] == '_')) {
        ++end;
    }
    return line.substr(at, end - at);
}

/// `joins_lines`: a `\\` at its end carries a directive on, as in C.
FirstBranches first_branches(std::string_view content, bool joins_lines) {
    FirstBranches out{std::string(content), {}, {}};
    std::vector<bool> past_first;  // for each open `#if`
    int hidden = 0;                // how many of them are past the first
    bool joined = false;           // the line before goes on in this one
    bool conditional = false;      // the line belongs to such a directive
    for (std::size_t start = 0; start < content.size();) {
        const std::size_t end =
            std::min(content.find('\n', start), content.size());
        std::string_view line = content.substr(start, end - start);
        if (line.ends_with('\r')) line.remove_suffix(1);

        constexpr std::string_view kByteOrderMark = "\xEF\xBB\xBF";
        const bool marked = start == 0 && line.starts_with(kByteOrderMark);
        const std::string_view word =
            joined ? std::string_view{}
                   : directive_word(
                         line.substr(marked ? kByteOrderMark.size() : 0));
        conditional = joined && conditional;
        if (word == "if" || word == "ifdef" || word == "ifndef") {
            conditional = true;
            past_first.push_back(false);
        } else if (word == "endif") {
            conditional = true;
            if (!past_first.empty()) {
                if (past_first.back()) --hidden;
                past_first.pop_back();
            }
        } else if (word == "else" || word == "elif" || word == "elifdef" ||
                   word == "elifndef") {
            conditional = true;
            if (!past_first.empty() && !past_first.back()) {
                past_first.back() = true;
                ++hidden;
            }
        }
        joined = joins_lines && line.ends_with('\\');

        if (conditional) {
            out.directives.push_back(
                static_cast<uint32_t>(out.other_branch.size()));
        }
        out.other_branch.push_back(hidden > 0 && !conditional);
        if (hidden > 0 || conditional) {
            std::fill_n(out.text.begin() + static_cast<std::ptrdiff_t>(start),
                        line.size(), ' ');
        }
        start = end + 1;
    }
    return out;
}

/// Calls `found` with each error node below `root`.
template <typename Found>
void for_each_error(TSNode root, const Found& found) {
    // A cursor: the children by index would cost the square of their number.
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    for (bool more = true; more;) {
        const TSNode node = ts_tree_cursor_current_node(&cursor);
        const bool inside = ts_node_has_error(node);
        if (inside && (ts_node_is_error(node) || ts_node_is_missing(node))) {
            found(node);
        }
        if (inside && ts_tree_cursor_goto_first_child(&cursor)) continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                more = false;
                break;
            }
        }
    }
    ts_tree_cursor_delete(&cursor);
}

/// The tree of the first branches, if it has fewer errors than `root`; else
/// null. It is only tried for an error that touches a conditional directive.
UniqueTree parse_with_fewer_errors(const FirstBranches& first,
                                   std::string_view ext, TSNode root) {
    const auto& directives = first.directives;
    int errors = 0;
    bool at_directive = false;
    for_each_error(root, [&](TSNode error) {
        ++errors;
        const uint32_t row = ts_node_start_point(error).row;
        const auto next = std::lower_bound(
            directives.begin(), directives.end(), row == 0 ? 0 : row - 1);
        at_directive |= next != directives.end() &&
                        *next <= ts_node_end_point(error).row + 1;
    });
    if (!at_directive) return nullptr;

    Language language{};
    if (!language_from_extension(ext, language)) return nullptr;
    PooledParser parser(language);
    if (!parser) return nullptr;
    UniqueTree tree(ts_parser_parse_string(
        parser.get(), nullptr, first.text.data(),
        static_cast<uint32_t>(first.text.size())));
    if (!tree) return nullptr;
    int left = 0;
    for_each_error(ts_tree_root_node(tree.get()), [&](TSNode) { ++left; });
    return left < errors ? std::move(tree) : nullptr;
}

/// By line, from 0: true where an error of the tree below `root` can hide a
/// function or a type: on its own lines, and in all of a declarator around it.
std::vector<bool> damaged_lines(TSNode root, std::size_t lines) {
    std::vector<bool> damaged(lines);
    for_each_error(root, [&](TSNode error) {
        const TSNode parent = ts_node_parent(error);
        const bool in_declarator =
            !ts_node_is_null(parent) &&
            std::string_view(ts_node_type(parent)).ends_with("declarator");
        const TSNode around = in_declarator ? parent : error;
        const std::size_t end = std::min<std::size_t>(
            ts_node_end_point(around).row + std::size_t{1}, lines);
        for (std::size_t line = ts_node_start_point(around).row; line < end;
             ++line) {
            damaged[line] = true;
        }
    });
    return damaged;
}

/// Whether `lines`, by line from 0, marks the line `line`, from 1.
bool is_marked(const std::vector<bool>& lines, int line) {
    return line >= 1 && line <= static_cast<int>(lines.size()) &&
           lines[static_cast<std::size_t>(line - 1)];
}

bool is_function_or_type(const Symbol& symbol) {
    switch (symbol.type) {
        case SymbolType::Function:
        case SymbolType::Method:
        case SymbolType::Constructor:
        case SymbolType::Class:
        case SymbolType::Interface:
        case SymbolType::Struct:
        case SymbolType::Record:
        case SymbolType::Enum:
        case SymbolType::Delegate:
        case SymbolType::Type:
            return true;
        default:
            return false;
    }
}

/// Keeps the entries whose line `lines` marks. `shapes` goes by the index of
/// `complexity`.
void keep_measured(std::vector<std::pair<PositionKey, int>>& complexity,
                   std::vector<FunctionShape>& shapes,
                   const std::vector<bool>& lines) {
    std::size_t kept = 0;
    for (std::size_t i = 0; i < complexity.size(); ++i) {
        if (!is_marked(lines, complexity[i].first.line)) continue;
        complexity[kept] = complexity[i];
        shapes[kept++] = shapes[i];
    }
    complexity.resize(kept);
    shapes.resize(kept);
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
    shapes_.clear();
    field_types_.clear();

    lines_.clear();
    lines_initialized_ = false;

    scope_stack_.clear();
    python_members_.clear();
    ref_id_ = 1;
    current_level_ = 0;
    in_import_context_ = false;
    in_trait_or_impl_body_ = false;
    visit_depth_ = 0;
    function_body_depth_ = 0;
    depth_limit_hit_ = false;

    complexity_stack_.clear();
    else_ifs_.clear();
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
    FirstBranches first;
    UniqueTree first_tree;
    if ((is_c_family() || lang_ == LangId::CSharp) && ts_node_has_error(root)) {
        first = first_branches(content_, is_c_family());
        first_tree = parse_with_fewer_errors(first, ext_, root);
    }
    SideEffectResultMap other_files;
    if (first_tree && side_effects_) other_files = side_effects_->take_results();
    visit_node(root);
    if (first_tree) {
        // The tree of the whole text tells about the other branches only, and
        // about functions and types that an error left in this tree can hide.
        const TSNode first_root = ts_tree_root_node(first_tree.get());
        const std::vector<bool> damaged =
            damaged_lines(first_root, first.other_branch.size());
        std::vector<Symbol> named;
        std::copy_if(symbols_.begin(), symbols_.end(),
                     std::back_inserter(named), [&](const Symbol& symbol) {
                         return is_function_or_type(symbol) &&
                                is_marked(damaged, symbol.line);
                     });
        auto declarations = declarations_;
        auto complexity = complexity_;
        auto shapes = shapes_;
        SideEffectResultMap records;
        if (side_effects_) {
            records = side_effects_->take_results();
            side_effects_->merge_results(std::move(other_files));
        }
        keep_only(first.other_branch);
        const std::string_view whole = std::exchange(content_, first.text);
        visit_node(first_root);
        content_ = whole;
        lines_.clear();  // views into the text of the first branches
        lines_initialized_ = false;

        // Where this tree has a function or a type, the other misread it, or
        // has the same one from another line on.
        std::erase_if(named, [&](const Symbol& symbol) {
            return std::any_of(
                symbols_.begin(), symbols_.end(), [&](const Symbol& listed) {
                    if (!is_function_or_type(listed)) return false;
                    return listed.line == symbol.line ||
                           (listed.type == symbol.type &&
                            listed.name == symbol.name &&
                            listed.line <= symbol.end_line &&
                            symbol.line <= listed.end_line);
                });
        });
        std::vector<bool> taken(first.other_branch.size());
        for (Symbol& symbol : named) {
            taken[static_cast<std::size_t>(symbol.line - 1)] = true;
            symbols_.push_back(std::move(symbol));
        }
        // What stands first for a place counts.
        absl::erase_if(declarations, [&](const auto& entry) {
            return !is_marked(taken, entry.first.line + 1);
        });
        declarations_.insert(declarations.begin(), declarations.end());
        keep_measured(complexity, shapes, taken);
        complexity_.insert(complexity_.end(), complexity.begin(),
                           complexity.end());
        shapes_.insert(shapes_.end(), shapes.begin(), shapes.end());
        if (side_effects_) {
            absl::erase_if(records, [&](const auto& entry) {
                const int line = entry.second.start_line;
                return !is_marked(first.other_branch, line) &&
                       !is_marked(taken, line);
            });
            side_effects_->merge_results(std::move(records));
        }
        const auto by_line = [](const auto& a, const auto& b) {
            return a.line < b.line;
        };
        std::stable_sort(symbols_.begin(), symbols_.end(), by_line);
        std::stable_sort(references_.begin(), references_.end(), by_line);
        std::stable_sort(scopes_.begin(), scopes_.end(),
                         [](const ScopeInfo& a, const ScopeInfo& b) {
                             return a.start_line < b.start_line;
                         });
    }
    keep_one_reference_per_site();

    // Cython recovery: cpdef/cdef functions produce ERROR nodes the tree walk
    // cannot turn into symbols. Detect Cython by the real path (ext_ has been
    // normalised to ".py") and recover them from a light source scan.
    if (path_.ends_with(".pyx") || path_.ends_with(".pxd")) {
        recover_cython_callables();
    }
}

void UnifiedExtractor::keep_only(const std::vector<bool>& lines) {
    const auto left_out = [&](int line) { return !is_marked(lines, line); };
    const auto out_by_line = [&](const auto& found) {
        return left_out(found.line);
    };
    std::erase_if(symbols_, out_by_line);
    std::erase_if(references_, out_by_line);
    std::erase_if(imports_, out_by_line);
    std::erase_if(blocks_, [&](const BlockBoundary& block) {
        return left_out(block.start + 1);
    });
    std::erase_if(scopes_, [&](const ScopeInfo& scope) {
        return scope.type != ScopeType::File &&
               scope.type != ScopeType::Folder && left_out(scope.start_line);
    });
    keep_measured(complexity_, shapes_, lines);
    absl::erase_if(declarations_, [&](const auto& entry) {
        return left_out(entry.first.line + 1);
    });
    absl::erase_if(declared_names_, [&](const auto& place) {
        return left_out(place.first);
    });
    // Of a node and of a function of the tree just left.
    handled_nodes_.clear();
    else_ifs_.clear();
    local_var_types_.clear();
}

ExtractionResults UnifiedExtractor::get_results() const {
    return {symbols_,     blocks_,       imports_,     scopes_,
            references_,  declarations_, complexity_, shapes_,
            field_types_,  depth_limit_hit_};
}

ExtractionResults UnifiedExtractor::take_results() {
    return {std::move(symbols_),      std::move(blocks_),
            std::move(imports_),      std::move(scopes_),
            std::move(references_),   std::move(declarations_),
            std::move(complexity_),   std::move(shapes_),
            std::move(field_types_),  depth_limit_hit_};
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
        complexity_stack_.push_back({});  // base cyclomatic complexity = 1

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

    bool opened_nesting = false;
    if (!complexity_stack_.empty()) {
        opened_nesting = count_complexity_point(node, node_type);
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

    const bool python_class =
        lang_ == LangId::Python && node_type == "class_definition";
    if (python_class) python_members_.push_back(python_class_members(node));

    // === RECURSE INTO CHILDREN ===
    uint32_t child_count = ts_node_child_count(node);
    for (uint32_t i = 0; i < child_count; ++i) {
        visit_node(ts_node_child(node, i));
    }

    if (python_class) python_members_.pop_back();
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

    if (opened_nesting && !complexity_stack_.empty()) {
        --complexity_stack_.back().nesting;
    }

    // Finalize complexity for function exit
    if (is_func && !complexity_stack_.empty()) {
        const ComplexityFrame frame = complexity_stack_.back();
        complexity_stack_.pop_back();
        complexity_.push_back({func_key, frame.cyclomatic});
        shapes_.push_back(frame.shape);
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

bool UnifiedExtractor::is_c_family() const {
    return family_ == LangFamily::kCFamily;
}

namespace {

bool is_if_type(std::string_view t) {
    return t == "if_statement" || t == "if_expression" || t == "if" ||
           t == "unless" || t == "if_modifier" || t == "unless_modifier";
}

}  // namespace

void UnifiedExtractor::count_else_branches(TSNode if_node) {
    const auto first_code_child = [&](TSNode node) {
        const uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            const TSNode child = ts_node_named_child(node, i);
            if (!ts_node_is_extra(child)) return child;
        }
        return TSNode{};
    };
    const auto note_else = [&](TSNode branch) {
        if (!ts_node_is_null(branch) &&
            get_node_type(branch) == "control_structure_body") {  // Kotlin
            branch = first_code_child(branch);
        }
        if (!ts_node_is_null(branch) && is_if_type(get_node_type(branch))) {
            else_ifs_.push_back(branch.id);
        } else {
            ++complexity_stack_.back().shape.cognitive;
        }
    };
    const uint32_t count = ts_node_child_count(if_node);
    for (uint32_t i = 0; i < count; ++i) {
        const TSNode child = ts_node_child(if_node, i);
        const std::string_view type = get_node_type(child);
        if (type == "else_clause") {
            note_else(first_code_child(child));
        } else if (type == "else") {
            if (ts_node_is_named(child)) {  // Ruby: the whole branch
                ++complexity_stack_.back().shape.cognitive;
                continue;
            }
            uint32_t next = i + 1;
            while (next < count &&
                   ts_node_is_extra(ts_node_child(if_node, next))) {
                ++next;
            }
            if (next >= count) continue;
            const TSNode branch = ts_node_child(if_node, next);
            // `else` as a token in front of its own clause is counted there.
            if (get_node_type(branch) != "else_clause") note_else(branch);
        }
    }
}

bool UnifiedExtractor::count_complexity_point(TSNode node,
                                              std::string_view node_type) {
    if (complexity_stack_.empty()) return false;
    // Only named nodes are decision points. Every bundled grammar also emits
    // ANONYMOUS keyword tokens whose type is the keyword itself (`if`,
    // `for`, `while`, `when`, `rescue`), so matching on the type alone
    // counted each `if` statement twice: once for `if_statement` and once
    // for its `if` token. Ruby's bare names (if, while, when, rescue,
    // conditional, binary, ...) are named statement nodes and still count.
    if (!ts_node_is_named(node)) return false;
    ComplexityFrame& frame = complexity_stack_.back();
    int& top = frame.cyclomatic;

    // A structure that nests adds 1 plus the levels around it.
    const auto open_nesting = [&frame]() {
        frame.shape.cognitive += 1 + frame.nesting;
        frame.shape.max_nesting =
            std::max(frame.shape.max_nesting, ++frame.nesting);
        return true;
    };

    if (is_if_type(node_type)) {
        ++top;
        count_else_branches(node);
        const auto noted =
            std::find(else_ifs_.begin(), else_ifs_.end(), node.id);
        if (noted == else_ifs_.end()) return open_nesting();
        else_ifs_.erase(noted);
        ++frame.shape.cognitive;
        return false;
    }
    if (node_type == "elsif" || node_type == "elif_clause" ||  // Ruby, Python
        node_type == "else_if_clause") {                       // PHP
        if (node_type != "else_if_clause") ++top;
        ++frame.shape.cognitive;
        if (node_type == "elsif") count_else_branches(node);
        return false;
    }

    if (node_type == "for_statement" ||
        node_type == "for_range_statement" ||
        node_type == "for_in_statement" ||
        node_type == "foreach_statement" ||  // C# / PHP
        node_type == "while_statement" ||
        node_type == "do_while_statement" ||
        node_type == "while_expression" ||   // Rust
        node_type == "for_expression" ||     // Rust
        node_type == "for" || node_type == "while" || node_type == "until" ||
        node_type == "while_modifier" || node_type == "until_modifier") {
        ++top;
        return open_nesting();
    }
    // Loops the cyclomatic count above does not have.
    if (is_loop_node(node_type)) return open_nesting();

    if (node_type == "switch_statement" ||
        node_type == "expression_switch_statement" ||
        node_type == "type_switch_statement" ||
        node_type == "select_statement" || node_type == "switch_expression" ||
        node_type == "match_expression" || node_type == "match_statement" ||
        node_type == "when_expression" || node_type == "case") {
        return open_nesting();
    }
    if (node_type == "case_clause" || node_type == "case_statement" ||
        node_type == "expression_case" || node_type == "type_case" ||
        node_type == "match_arm" ||       // Rust
        node_type == "when_entry" ||      // Kotlin
        node_type == "switch_case" ||     // JS / TS
        node_type == "switch_default" ||  // JS / TS
        node_type == "switch_label" ||    // Java
        node_type == "switch_section" ||  // C#
        node_type == "when" || node_type == "in_clause") {
        ++top;
        return false;
    }
    if (node_type == "conditional_expression" ||
        node_type == "ternary_expression" || node_type == "conditional" ||
        node_type == "catch_clause" || node_type == "except_clause" ||
        node_type == "rescue" || node_type == "rescue_modifier") {
        ++top;
        return open_nesting();
    }
    // Kotlin names its operators by node. The cyclomatic count never had them.
    if (node_type == "conjunction_expression" ||
        node_type == "disjunction_expression") {
        if (get_node_type(ts_node_child(node, 0)) != node_type) {
            ++frame.shape.cognitive;
        }
        return false;
    }
    if (node_type != "binary_expression" &&
        node_type != "boolean_operator" &&  // Python
        node_type != "binary") {
        return false;
    }
    const auto short_circuit = [this](TSNode binary) -> std::string_view {
        if (ts_node_child_count(binary) < 3) return {};
        const TSNode op = ts_node_child(binary, 1);
        if (ts_node_is_null(op)) return {};
        const std::string_view type = get_node_type(op);
        if (type == "&&" || type == "||" || type == "and" || type == "or") {
            return type;
        }
        return {};
    };
    const std::string_view op = short_circuit(node);
    if (op.empty()) return false;
    ++top;
    // `a && b && c` is one run: only its innermost operator adds.
    const TSNode left = ts_node_child(node, 0);
    if (get_node_type(left) != node_type || short_circuit(left) != op) {
        ++frame.shape.cognitive;
    }
    return false;
}

bool UnifiedExtractor::is_declaration_node(std::string_view t) {
    return t == "function_declaration" || t == "method_declaration" ||
           t == "function_definition" || t == "function_item" ||
           t == "method_definition" || t == "method" ||
           t == "singleton_method" ||
           t == "class_declaration" || t == "abstract_class_declaration" ||
           t == "class_definition" ||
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

std::string_view UnifiedExtractor::cpp_function_name(TSNode node) {
    const TSNode name_node = cpp_function_declarator_name(node);
    if (ts_node_is_null(name_node)) return {};
    const std::string_view name = node_text(name_node);
    if (lang_ != LangId::Cpp) return name;
    const auto [suite, test_case] = google_test_names(node, name);
    if (ts_node_is_null(suite)) return name;
    google_test_name_.assign(node_text(suite));
    google_test_name_ += '.';
    google_test_name_ += node_text(test_case);
    return google_test_name_;
}

std::string_view UnifiedExtractor::extract_function_name(
    TSNode node, std::string_view node_type) {
    TSNode name_node = ts_node_child_by_field_name(
        node, "name", static_cast<uint32_t>(std::strlen("name")));
    if (!ts_node_is_null(name_node)) {
        return node_text(name_node);
    }

    // C/C++: shared with the symbol path, so that the side-effect function key
    // equals the symbol name.
    const std::string_view cpp_name = cpp_function_name(node);
    if (!cpp_name.empty()) return cpp_name;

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

    // Function literals under the name of a variable or a property
    if (node_type == "arrow_function" || node_type == "function_expression" ||
        node_type == "generator_function") {
        const TSNode name = naming_of_function_literal(node).second;
        if (!ts_node_is_null(name)) return node_text(name);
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
            type == "preproc_if_in_attribute_list" ||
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
        const TSNode naming = naming_of_function_literal(node).first;
        if (!ts_node_is_null(naming)) return ts_node_start_point(naming);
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

}  // namespace lci::parser
