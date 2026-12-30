#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <lci/language_map.h>
#include <lci/reference.h>
#include <lci/scope.h>
#include <lci/side_effects.h>
#include <lci/symbol.h>
#include <lci/types.h>

// tree-sitter declares these inside `extern "C"`; the forward declarations
// must match that language linkage or gcc-13/clang-18 reject the later
// <tree_sitter/api.h> include as a conflicting declaration.
extern "C" {
struct TSNode;
struct TSPoint;
struct TSTree;
}

namespace lci {
class SideEffectAnalyzer;
}

namespace lci::parser {

/// Zero-allocation key for line:column lookups.
/// Replaces string formatting for position-based maps.
struct PositionKey {
    int line{};
    int column{};

    bool operator==(const PositionKey& other) const {
        return line == other.line && column == other.column;
    }
};

/// Hash function for PositionKey to use in unordered containers.
struct PositionKeyHash {
    std::size_t operator()(const PositionKey& k) const {
        return static_cast<std::size_t>(k.line) * 131071 +
               static_cast<std::size_t>(k.column);
    }
};

/// Signature and doc comment extracted from a declaration node.
struct DeclarationInfo {
    std::string signature;
    std::string doc_comment;
};

/// Scope stack entry used during AST traversal.
struct ScopeStackEntry {
    ScopeType scope_type{};
    std::string name;
    int start_line{};
    int end_line{};
};

/// What the extraction walk measures about one function besides its
/// cyclomatic complexity.
///   cognitive   — after SonarSource's cognitive complexity: an if, loop,
///                 switch, catch or ternary adds 1 plus the number of such
///                 structures around it; an else, an else-if and each run of
///                 one short-circuit operator add 1.
///   max_nesting — the most of those structures inside one another.
struct FunctionShape {
    int cognitive = 0;
    int max_nesting = 0;
};

/// Results from a unified extraction pass.
struct ExtractionResults {
    std::vector<Symbol> symbols;
    std::vector<BlockBoundary> blocks;
    std::vector<Import> imports;
    std::vector<ScopeInfo> scopes;
    std::vector<Reference> references;
    // Position-keyed (0-based row/column of the declaration node). A vector
    // here meant lookup_declaration scanned it once per symbol.
    absl::flat_hash_map<PositionKey, DeclarationInfo, PositionKeyHash>
        declarations;
    std::vector<std::pair<PositionKey, int>> complexity;
    /// One entry for each entry of `complexity`, at the same index.
    std::vector<FunctionShape> shapes;
    std::vector<::lci::FieldType> field_types;
    /// True when the visit_node depth guard pruned a subtree (pathologically
    /// deep expression nesting). Symbols/refs under the pruned subtree are
    /// absent; everything outside it is intact. A diagnostic is also logged.
    bool depth_limit_hit = false;
};

/// Performs all AST extraction in a single tree walk.
///
/// Consolidates 6+ separate passes into one traversal:
/// 1. Scope hierarchy extraction
/// 2. Reference extraction (language-specific)
/// 3. Declaration metadata (signatures, doc comments)
/// 4. Complexity calculation per function
/// 5. Symbol, block, and import extraction
/// 6. Type relationship extraction
///
/// Mirrors Go's UnifiedExtractor in internal/parser/unified_extractor.go.
class UnifiedExtractor {
  public:
    UnifiedExtractor() = default;

    /// Initializes the extractor for a specific file.
    void init(std::string_view content, FileID file_id,
              std::string_view ext, std::string_view path);

    /// Resets state while keeping allocated capacity for reuse via pool.
    void reset();

    /// Performs the single-pass extraction on a parsed tree.
    /// Returns silently if tree is null (expected for unparseable files).
    void extract(TSTree* tree);

    /// Returns all extraction results.
    ExtractionResults get_results() const;

    /// Move-returning accessor: drains the result vectors out of the
    /// extractor (zero copies) for callers that consume them immediately,
    /// e.g. the indexing pipeline's per-file processing.
    ExtractionResults take_results();

    /// Routes per-function side-effect facts (writes, throws, calls, channel
    /// ops) discovered during the tree walk into `sink`. When null (the
    /// default), the side-effect lifecycle is skipped entirely so the hot
    /// indexing path pays nothing. The sink must outlive the extract() call;
    /// records are keyed by the file path + 1-based start line so they line up
    /// with SideEffectAnalyzer::populate_from_index and get_result.
    void set_side_effect_sink(SideEffectAnalyzer* sink) { side_effects_ = sink; }

    /// Looks up declaration info (signature, doc comment) by 1-based position.
    /// Returns empty strings if not found.
    std::pair<std::string_view, std::string_view>
    lookup_declaration(int line, int column) const;

  private:
    // Core visitor that extracts all data types in a single pass.
    void visit_node(TSNode node);

    /// Forgets what was found outside of the lines marked in `lines`.
    void keep_only(const std::vector<bool>& lines);

    // Node type caching to reduce tree-sitter API calls.
    // Returns cached type or queries and caches it.
    std::string_view get_node_type(TSNode node);

    /// The first child that is no attribute, annotation or decorator; null
    /// when there is none.
    TSNode first_declaring_child(TSNode node);

    /// Where a declaration is placed: past the attributes in front of it, so
    /// that `[Fact]` on a line of its own does not move the method up.
    TSPoint declaration_start(TSNode node);

    /// Where the symbol of a function is placed: `const f = () => 1` starts at
    /// `f`. The facts about a function find its symbol by this place.
    TSPoint function_start(TSNode node);

    // True when entering this node swaps in a fresh local type env (a
    // function/method definition in every language whose reference handler
    // clears local_var_types_). visit_node snapshots the enclosing env on
    // entry and restores it on exit so a nested function/arrow/closure
    // cannot clobber the enclosing function's receiver types. Go's
    // func_literal is excluded: closures deliberately inherit the env.
    bool swaps_local_type_env(std::string_view node_type) const;

    // Returns true if the node type represents a function definition.
    static bool is_function_node(std::string_view node_type);

    // Returns true if variables inside the node are local to it.
    static bool is_local_owner_node(std::string_view node_type);

    // Returns true if the node type represents a loop construct.
    static bool is_loop_node(std::string_view node_type);

    // Returns true if the node type represents a declaration.
    static bool is_declaration_node(std::string_view node_type);

    // The name of a C/C++ function: `Suite.Case` for a GoogleTest, else as its
    // declarator writes it. The view lasts until the next call.
    std::string_view cpp_function_name(TSNode node);

    // Extracts the function name from a function node. The view lasts until
    // the next call.
    std::string_view extract_function_name(TSNode node,
                                           std::string_view node_type);

    // Returns lazily-split content lines for context extraction.
    const std::vector<std::string_view>& get_lines();

    // Builds a fully qualified name from the current scope stack.
    std::string build_full_qualified_name(std::string_view name) const;

    // Extracts text from a node as a string_view into content_.
    std::string_view node_text(TSNode node) const;

    /// How much of `caught_var` survives into the call-argument region
    /// `args`: Full for the bare error (or a stack/cause-preserving view),
    /// Lossy for a message-shaped projection, None when it is absent.
    /// Language-aware — see CauseFidelity in <lci/side_effects.h>.
    CauseFidelity cause_fidelity(TSNode args, std::string_view caught_var);

    // --- Scope extraction ---
    // Returns a ScopeStackEntry if this node creates a new scope.
    // Returns has_value=true if a scope was pushed.
    bool process_scope_node(TSNode node, std::string_view node_type,
                            ScopeStackEntry& out);

    // Extracts Go type name from a type_declaration node.
    std::string_view extract_go_type_name(TSNode node);

    // --- Symbol/block/import extraction ---
    void process_symbol_node(TSNode node, std::string_view node_type);

    /// The one place that adds a symbol. What more an extractor knows about it
    /// goes into the returned one, which the next symbol may move.
    Symbol& add_symbol(std::string_view name, SymbolType type, TSPoint start,
                       TSPoint end);
    void add_block(std::string_view name, BlockType type, TSPoint start,
                   TSPoint end);
    /// Adds what `node` declares under the name in `name_node`, with its block
    /// if it has one. Where a declaration has no node of its own (a member of
    /// an enum, a name in a pattern), its name is both. Null, and nothing
    /// added, when there is no name.
    Symbol* add_declaration(TSNode node, TSNode name_node, SymbolType type,
                            std::optional<BlockType> block = std::nullopt);
    void add_import(std::string_view path, TSNode node);
    /// What every function and method says about itself in its declaration.
    void describe_callable(Symbol& sym, TSNode node);

    void extract_function(TSNode node, std::string_view node_type);
    Symbol* extract_method(TSNode node);
    /// Declared visibility from modifier children (private/protected/...).
    SymbolVisibility scan_declared_visibility(TSNode node);
    /// scan_declared_visibility adjusted for Rust (no pub = private; mod
    /// tests = private test scaffolding).
    SymbolVisibility effective_visibility(TSNode node);
    SymbolVisibility csharp_default_visibility(TSNode node);
    bool is_abstract_method(TSNode node);
    /// Rust: item under `mod tests` or carrying #[cfg(test)].
    bool is_rust_test_scaffold(TSNode node);
    /// A function_definition directly in a class body (Python def in a
    /// class block, C/C++ member defined in-class): extracted as Method.
    void extract_function_definition_method(TSNode node);
    void extract_rust_method(TSNode node);
    void extract_arrow_function_dual(TSNode func_node, TSNode decl_node);
    /// `{ close: () => {} }` -> Method.
    void extract_object_function(TSNode func_node, TSNode pair);
    // Counts declared parameter names of a function/method node (the
    // Symbol::parameter_count writer). 0 when no parameter list resolves.
    uint8_t count_parameter_names(TSNode node);
    void extract_class(TSNode node);
    void extract_type_declaration(TSNode node);
    void extract_type_alias(TSNode node);
    /// C-family `typedef ... Name;` (type_definition node) — the alias itself
    /// was never a symbol; a `typedef struct X {...} X;` only surfaced X:struct.
    void extract_c_typedef(TSNode node);
    /// Kotlin `companion object [Name] { ... }` -> Companion.
    void extract_kotlin_companion(TSNode node);
    void extract_impl(TSNode node);
    void extract_variable(TSNode node);
    /// Adds one variable per name that a destructuring pattern declares.
    void extract_pattern_variables(TSNode pattern);
    /// The names that a pattern, or a list of targets, declares or assigns.
    /// `a.b` and `a[0]` in it use `a` and are left out.
    void pattern_names(TSNode pattern, int depth,
                       std::vector<TSNode>& names);
    /// Python `name = value` at module or class-body level -> Variable, and
    /// the first `self.name = value` in the methods of a class -> Field.
    /// Function-local assignments are deliberately not indexed.
    void extract_python_assignment(TSNode node);
    /// Adds what an assignment to `target` declares on `self`.
    void extract_python_self_attributes(TSNode target);
    /// The names that the body of a class declares, its functions included.
    absl::flat_hash_set<std::string_view> python_class_members(TSNode node);
    /// Adds the Cython functions that the Python grammar has no node for.
    void recover_cython_callables();
    /// Ruby `CONST = value` -> Constant.
    void extract_ruby_constant(TSNode node);
    /// Ruby `attr_accessor :a, :b` -> one Method symbol per symbol argument.
    void extract_ruby_attr_accessor(TSNode node);
    /// C/C++ locals + parameters (the extractor gap that left
    /// get_context's variable_context empty for C++ symbols).
    void extract_cpp_parameter(TSNode node);
    void extract_cpp_init_declarator(TSNode node);
    void extract_cpp_local_declaration(TSNode node);
    /// `int f(int);` and, in a class, `void m();`: declarations of functions
    /// whose body is elsewhere.
    void extract_cpp_prototypes(TSNode node);
    /// A function that `node` declares without a body.
    void add_prototype(TSNode node, TSNode name_node, SymbolType type,
                       bool abstract);
    /// Digs through pointer/reference/array/parenthesized declarators to
    /// the named identifier; null node if none.
    TSNode declarator_identifier(TSNode declarator);
    bool is_c_family() const;
    void extract_go_variable(TSNode node, std::string_view node_type);
    void extract_constructor(TSNode node);
    void extract_property(TSNode node);
    void extract_field(TSNode node);
    void extract_cpp_fields(TSNode node);
    void extract_go_embedded_field(TSNode node);

    // --- Language-specific extraction (in unified_extractor_<family>.cpp) ---
    // Java and C#, so with the shared ones
    void extract_constructor_declaration(TSNode node);
    // C#
    /// Name of the C# type that `node` is declared in; empty outside one.
    std::string_view enclosing_type_name(TSNode node);
    void extract_using_directive(TSNode node);
    void extract_csharp_declarators(TSNode node, SymbolType type);
    void extract_event(TSNode node);
    void extract_csharp_field(TSNode node);
    // PHP
    void extract_php_const(TSNode node);
    void extract_php_property(TSNode node);
    // C/C++
    void extract_preproc_include(TSNode node);
    // Kotlin
    /// Kotlin `val`/`var` property: Class body -> Property, file level ->
    /// Variable, `const val` -> Constant. Function-local declarations are
    /// skipped (they are not top-level symbols).
    void extract_kotlin_property(TSNode node);
    // Zig
    void extract_zig_import(TSNode node);
    void extract_zig_struct(TSNode node);

    // Import extraction
    void extract_js_import(TSNode node);
    void extract_go_import(TSNode node);

    bool is_arrow_function_declarator(TSNode node);
    /// What gives a function literal its name, and that name: the declarator
    /// of `const f = () => 1`, the pair of `{ f: () => 1 }`. Null nodes when
    /// nothing does.
    std::pair<TSNode, TSNode> naming_of_function_literal(TSNode func_node);

    // --- Declaration metadata extraction ---
    void process_declaration_node(TSNode node, std::string_view node_type);
    /// Keeps the signature and the comment for the symbol that starts where
    /// `node` does.
    void note_declaration(TSNode node, std::string signature);
    /// The text of a function's declaration, without its body.
    std::string extract_signature(TSNode node);
    std::string extract_doc_comment(TSNode node);
    /// The string that opens the body of a function or class; empty if none.
    std::string_view python_docstring(TSNode node);

    // --- Reference extraction (in unified_extractor_<family>.cpp) ---
    void process_reference_node(TSNode node, std::string_view node_type);
    void process_go_reference(TSNode node, std::string_view node_type);
    void process_js_reference(TSNode node, std::string_view node_type);
    void process_python_reference(TSNode node, std::string_view node_type);
    void process_java_reference(TSNode node, std::string_view node_type);
    void process_csharp_reference(TSNode node, std::string_view node_type);
    void process_rust_reference(TSNode node, std::string_view node_type);
    void process_php_reference(TSNode node, std::string_view node_type);
    void process_kotlin_reference(TSNode node, std::string_view node_type);
    void process_ruby_reference(TSNode node, std::string_view node_type);
    void process_zig_reference(TSNode node, std::string_view node_type);
    void process_c_family_reference(TSNode node, std::string_view node_type);
    // Of several languages, in unified_extractor_references.cpp:
    /// Adds a call through a receiver, as "Type.method" where its type is known.
    void add_qualified_call(Reference cref, std::string_view recv_text,
                            std::string_view method_text);
    void seed_method_types(TSNode node);
    void add_constructor_call(TSNode node);
    Reference create_reference(TSNode node, ReferenceType ref_type,
                               RefStrength strength);
    // Call reference on the callee-name node with the call site's argument
    // count read from `call_node` (255 when no argument container is found).
    // Arity lets resolution tell overload delegation from recursion.
    Reference create_call_reference(TSNode name_node, TSNode call_node);
    static uint8_t call_argument_count(TSNode call_node);

    // --- Complexity tracking ---
    /// Counts `node` into the innermost function. Returns true when the node
    /// opens a nesting level; the caller closes it after the children.
    bool count_complexity_point(TSNode node, std::string_view node_type);
    /// Reads the else branches of an if: a plain else adds to the cognitive
    /// score, an else-if is noted so that it does not nest.
    void count_else_branches(TSNode if_node);

    // --- Type relationship extraction (in unified_extractor_<family>.cpp) ---
    void process_type_relationships(TSNode node, std::string_view node_type);
    void process_go_type_relationships(TSNode node, std::string_view node_type);
    void process_js_type_relationships(TSNode node, std::string_view node_type);
    void process_python_type_relationships(TSNode node,
                                           std::string_view node_type);
    void process_php_type_relationships(TSNode node,
                                        std::string_view node_type);

    // --- Side effect tracking (in unified_extractor_side_effects.cpp) ---
    void process_side_effect_node(TSNode node, std::string_view node_type);
    void begin_inner_function(TSNode node, std::string_view node_type);
    void begin_side_effects(TSNode node, std::string_view node_type,
                            int enclosing_frame);
    void analyze_nested_functions();
    void walk_side_effects(TSNode node, int depth);

    /// The guard and the branch that were in force before a node.
    struct SideEffectArm {
        bool guarded = false;
        uint32_t branch_before = 0;
    };
    SideEffectArm enter_side_effect_arm(TSNode node,
                                        std::string_view node_type);
    void leave_side_effect_arm(const SideEffectArm& arm);
    /// The names in the `name` fields of a declaration.
    std::vector<std::string_view> name_fields(TSNode node) const;
    // Registers the current function's parameters (and Go/method receiver) with
    // the side-effect sink so end_function can tell a param write from a global
    // write. Called once on entry to the outermost tracked function.
    void register_function_signature(TSNode node, std::string_view node_type);
    // Records a write to the base identifier of an lvalue node (descends member
    // / subscript expressions to the leftmost identifier).
    void record_lvalue_write(TSNode lvalue, int line, int column);
    // True when node_type opens a cleanup-guard scope for the current language
    // (defer/errdefer/finally/ensure/using/with) — release calls inside count
    // as guarded release credit; visit_node maintains se_guard_depth_ with it.
    bool is_se_guard_node(std::string_view node_type) const;
    /// One arm of a mutually exclusive choice (switch case, else arm).
    bool is_se_branch_node(std::string_view node_type) const;
    /// Records a finding when a finally/ensure block returns or throws,
    /// discarding any exception propagating through it.
    void check_finally_hijack(TSNode node);
    // Walks one catch/except/rescue clause's subtree, classifies its body
    // syntactically, and reports it to the sink as a CatchSiteInfo.
    void process_catch_site(TSNode node, std::string_view node_type);
    // Go dropped-error detection over assignment / short-var-declaration
    // statements (`_ = err`, `v, _ := f()`).
    void process_go_error_drop(TSNode node, std::string_view node_type);

    // Input data
    std::string_view content_;
    FileID file_id_{};
    std::string_view ext_;
    std::string_view path_;
    // What cpp_function_name puts together: no text of the file has it.
    std::string google_test_name_;
    // Canonical language identity/family from language_map (the single
    // routing table), set once in init(). Every per-language dispatch in the
    // extractor reads these — never raw ext_ comparisons — so case-variant
    // and alias extensions (.mjs, .pyi, .hh, .PY, ...) route identically to
    // grammar selection.
    LangId lang_{LangId::Unknown};
    LangFamily family_{LangFamily::kUnknown};

    /// JavaScript or TypeScript (the two LangIds sharing the JS handlers).
    bool is_js_ts() const {
        return lang_ == LangId::JavaScript || lang_ == LangId::TypeScript;
    }

    // Output collections (pre-allocated for reuse)
    std::vector<Symbol> symbols_;
    std::vector<BlockBoundary> blocks_;
    std::vector<Import> imports_;
    std::vector<ScopeInfo> scopes_;
    std::vector<Reference> references_;
    /// Where a declaration gives its own name: that names, it does not use.
    absl::flat_hash_set<std::pair<int, int>> declared_names_;
    /// The names that a Python `global` or `nonlocal` of this file gives.
    absl::flat_hash_set<std::string> outer_names_;
    absl::flat_hash_map<PositionKey, DeclarationInfo, PositionKeyHash>
        declarations_;
    std::vector<std::pair<PositionKey, int>> complexity_;
    std::vector<FunctionShape> shapes_;
    std::vector<::lci::FieldType> field_types_;

    // Cached content lines (lazily initialized)
    std::vector<std::string_view> lines_;
    bool lines_initialized_{};

    // Context tracking during traversal
    std::vector<ScopeStackEntry> scope_stack_;
    /// For each Python class around the node, the members found so far: a
    /// later `self.name = ...` sets one of them and declares nothing.
    std::vector<absl::flat_hash_set<std::string_view>> python_members_;
    uint64_t ref_id_{1};
    int current_level_{};
    bool in_import_context_{};
    bool in_trait_or_impl_body_{};

    // Recursion guard for visit_node: deep expression nesting (a long
    // a+a+... chain is a left-leaning binary tree) would otherwise overflow
    // the indexer thread's stack. 512 frames is far beyond real code and
    // far inside an 8 MiB stack at visit_node's frame size.
    static constexpr int kMaxVisitDepth = 512;
    int visit_depth_{};
    // Open is_local_owner_node nodes: a variable found while it is above
    // zero is local to a function.
    int function_body_depth_{};
    bool depth_limit_hit_{};

    // Side-effect sink (optional). When set, the tree walk drives the
    // SideEffectAnalyzer per-function lifecycle. se_func_depth_ tracks function
    // nesting so effects in nested functions/closures are conservatively
    // attributed to the enclosing top-level function (the analyzer holds one
    // function context at a time); nested_functions_ are those that are
    // symbols, which get a result of their own afterwards, each with the
    // analyzer's frame of names around it.
    SideEffectAnalyzer* side_effects_{};
    std::vector<std::pair<TSNode, int>> nested_functions_;
    int se_func_depth_{};
    // Depth of enclosing cleanup-guard scopes (defer/finally/ensure/using/
    // with); >0 means calls here carry guarded release/acquire credit.
    int se_guard_depth_{};
    /// Nearest enclosing alternative-branch node's start byte; see
    /// WorkOp::branch_id. 0 at statement level.
    uint32_t se_branch_id_{};

    // Complexity tracking (stack for nested functions)
    struct ComplexityFrame {
        int cyclomatic = 1;
        FunctionShape shape;
        int nesting = 0;
    };
    std::vector<ComplexityFrame> complexity_stack_;
    /// If nodes that are the else branch of another if and are still to be
    /// visited. Found from above: asking a node for its parent walks the tree
    /// from the root.
    std::vector<const void*> else_ifs_;
    PositionKey current_func_key_{};
    bool has_current_func_{};

    // Node-type caching deliberately removed (perf record showed the
    // linear-scan cache was 20.36% of CPU on real-project indexing).
    // ts_node_type returns into tree-sitter's interned static table —
    // no caching needed.

    // Handled nodes set (for context-aware reference extraction).
    // Membership is probed once per candidate node in every per-language
    // reference walk, so a linear vector scan made the walk O(refs^2) per
    // file; a hash set keeps each probe O(1). Cleared per file in init().
    absl::flat_hash_set<uintptr_t> handled_nodes_;

    void note_declared_name(TSNode node, std::string_view node_type);
    /// True when a `global` or `nonlocal` of the function around it names it.
    bool named_outer_in_function(TSNode name) const;
    void keep_one_reference_per_site();

    // Scope-based type resolution (SCIP base case): per-function map of local
    // identifier -> type name, built syntactically (receiver, typed params,
    // simple typed/constructor decls). Lets a method call `recv.M()` be emitted
    // as a receiver-type-qualified ref `Type.M`, which the resolver matches to
    // the method whose receiver type is `Type` — instead of a bare name that
    // collides across same-named methods. Cleared on entering a top-level
    // function/method; closures inherit the enclosing map. Write-path only.
    absl::flat_hash_map<std::string, std::string> local_var_types_;
    // Zig file-level import aliases: `const m = @import("x.zig")` -> m maps
    // to file stem "x". File-scoped (not cleared per function): a call
    // m.func() qualifies as "x.func" so resolution has import evidence.
    absl::flat_hash_map<std::string, std::string> zig_module_aliases_;
    // Kotlin class-property types (body properties + primary-constructor
    // parameters). Class-scoped: survives across the class's methods, unlike
    // local_var_types_ (cleared per function). Cleared on class entry/file.
    absl::flat_hash_map<std::string, std::string> kotlin_property_types_;
    void seed_go_local_types(TSNode fn_node, bool is_method);
    void record_go_local_var(TSNode decl_node);
    // Nearest enclosing class/struct scope name (for self/this typing in
    // class-based languages); empty if not inside one.
    std::string enclosing_class_name() const;
};

/// Thread-local pool of UnifiedExtractor instances.
/// Reduces allocation overhead by reusing extractors with pre-allocated buffers.
}  // namespace lci::parser
