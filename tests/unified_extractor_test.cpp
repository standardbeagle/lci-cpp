#include <lci/analysis/side_effect_analyzer.h>
#include <lci/parser/parser.h>
#include <lci/parser/unified_extractor.h>

#include <gtest/gtest.h>
#include <tree_sitter/api.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace lci::parser {
namespace {

// Helper: parse source code and return the tree.
UniqueTree parse(Language lang, std::string_view src) {
    UniqueParser parser = make_parser(lang);
    if (!parser) return nullptr;
    TSTree* raw = ts_parser_parse_string(
        parser.get(), nullptr, src.data(),
        static_cast<uint32_t>(src.size()));
    return UniqueTree(raw);
}

// Helper: find symbol by name in results.
const Symbol* find_symbol(const ExtractionResults& r,
                          std::string_view name) {
    for (const auto& s : r.symbols) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

// Helper: find block by name in results.
const BlockBoundary* find_block(const ExtractionResults& r,
                                std::string_view name) {
    for (const auto& b : r.blocks) {
        if (b.name == name) return &b;
    }
    return nullptr;
}

// Helper: count symbols of a given type.
int count_symbols(const ExtractionResults& r, SymbolType type) {
    int n = 0;
    for (const auto& s : r.symbols) {
        if (s.type == type) ++n;
    }
    return n;
}

// Helper: count references of a given type.
int count_refs(const ExtractionResults& r, ReferenceType type) {
    int n = 0;
    for (const auto& ref : r.references) {
        if (ref.type == type) ++n;
    }
    return n;
}

// Helper: find complexity for a position key.
int find_complexity(const ExtractionResults& r, int line, int column) {
    for (const auto& [key, cx] : r.complexity) {
        if (key.line == line && key.column == column) return cx;
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Go extraction tests
// ---------------------------------------------------------------------------

constexpr std::string_view kGoSource = R"(package main

import "fmt"

type Greeter interface {
	Greet(name string) string
}

type MyStruct struct {
	Name string
	Age  int
}

func (m *MyStruct) Greet(name string) string {
	if name == "" {
		return "Hello, World!"
	}
	return fmt.Sprintf("Hello, %s!", name)
}

func add(a, b int) int {
	return a + b
}

var globalVar = 42

const Pi = 3.14159
)";

TEST(UnifiedExtractorTest, GoFunctions) {
    auto tree = parse(Language::Go, kGoSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kGoSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // Should find the add function
    const Symbol* add_sym = find_symbol(r, "add");
    ASSERT_NE(add_sym, nullptr);
    EXPECT_EQ(add_sym->type, SymbolType::Function);

    // Should find the Greet method (Go method_declaration)
    const Symbol* greet_sym = find_symbol(r, "Greet");
    ASSERT_NE(greet_sym, nullptr);
    EXPECT_EQ(greet_sym->type, SymbolType::Method);

    // Parameter counts: `func add(a, b int)` declares TWO names in one
    // parameter_declaration; `Greet(name string)` declares one (the
    // receiver is a separate field and is not a parameter). This field
    // previously had no writer anywhere, so the /list-symbols params
    // sort ranked an all-zero column.
    EXPECT_EQ(add_sym->parameter_count, 2);
    EXPECT_EQ(greet_sym->parameter_count, 1);
}

TEST(UnifiedExtractorTest, ParameterCountsAcrossLanguages) {
    {
        constexpr std::string_view src =
            "def solo():\n    pass\n\n"
            "def trio(a, b, c=1):\n    pass\n";
        auto tree = parse(Language::Python, src);
        ASSERT_NE(tree.get(), nullptr);
        UnifiedExtractor ue;
        ue.init(src, 1, ".py", "m.py");
        ue.extract(tree.get());
        auto r = ue.get_results();
        ASSERT_NE(find_symbol(r, "solo"), nullptr);
        EXPECT_EQ(find_symbol(r, "solo")->parameter_count, 0);
        ASSERT_NE(find_symbol(r, "trio"), nullptr);
        EXPECT_EQ(find_symbol(r, "trio")->parameter_count, 3);
    }
    {
        constexpr std::string_view src =
            "int pair(int a, char b) { return a; }\n"
            "void none() {}\n";
        auto tree = parse(Language::Cpp, src);
        ASSERT_NE(tree.get(), nullptr);
        UnifiedExtractor ue;
        ue.init(src, 1, ".cpp", "m.cpp");
        ue.extract(tree.get());
        auto r = ue.get_results();
        ASSERT_NE(find_symbol(r, "pair"), nullptr);
        EXPECT_EQ(find_symbol(r, "pair")->parameter_count, 2);
        ASSERT_NE(find_symbol(r, "none"), nullptr);
        EXPECT_EQ(find_symbol(r, "none")->parameter_count, 0);
    }
    {
        constexpr std::string_view src =
            "function two(x, y) { return x; }\n"
            "const one = (z) => z;\n";
        auto tree = parse(Language::JavaScript, src);
        ASSERT_NE(tree.get(), nullptr);
        UnifiedExtractor ue;
        ue.init(src, 1, ".js", "m.js");
        ue.extract(tree.get());
        auto r = ue.get_results();
        ASSERT_NE(find_symbol(r, "two"), nullptr);
        EXPECT_EQ(find_symbol(r, "two")->parameter_count, 2);
        ASSERT_NE(find_symbol(r, "one"), nullptr);
        EXPECT_EQ(find_symbol(r, "one")->parameter_count, 1);
    }
}

TEST(UnifiedExtractorTest, GoTypes) {
    auto tree = parse(Language::Go, kGoSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kGoSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // Should find MyStruct as struct
    const Symbol* my_struct = find_symbol(r, "MyStruct");
    ASSERT_NE(my_struct, nullptr);
    EXPECT_EQ(my_struct->type, SymbolType::Struct);

    // Should find Greeter as interface
    const Symbol* greeter = find_symbol(r, "Greeter");
    ASSERT_NE(greeter, nullptr);
    EXPECT_EQ(greeter->type, SymbolType::Interface);
}

TEST(UnifiedExtractorTest, GoVariablesAndConstants) {
    auto tree = parse(Language::Go, kGoSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kGoSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* gv = find_symbol(r, "globalVar");
    ASSERT_NE(gv, nullptr);
    EXPECT_EQ(gv->type, SymbolType::Variable);

    const Symbol* pi = find_symbol(r, "Pi");
    ASSERT_NE(pi, nullptr);
    EXPECT_EQ(pi->type, SymbolType::Constant);
}

// Go groups declarations in `var ( ... )` / `const ( ... )` blocks, which
// nest their specs one level deeper than a single-line declaration. The
// extractor only inspected DIRECT children of the declaration, so every
// grouped name was dropped: `lci browse binding/form_mapping.go` on gin
// listed its first symbol at line 32 and skipped the three package errors
// above it, while `lci refs ErrConvertMapStringSlice` still resolved both
// the declaration and its use. The index knew the references and not the
// declaration.
TEST(UnifiedExtractorTest, GoGroupedVarAndConstBlocks) {
    constexpr std::string_view kSource = R"(package main

import "errors"

var (
	errUnknownType = errors.New("unknown type")

	// ErrConvertMapStringSlice can not convert to map[string][]string
	ErrConvertMapStringSlice = errors.New("can not convert")
)

const (
	StatusOK   = 200
	StatusFail = 500
)
)";
    auto tree = parse(Language::Go, kSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* first = find_symbol(r, "errUnknownType");
    ASSERT_NE(first, nullptr) << "grouped var members must be indexed";
    EXPECT_EQ(first->type, SymbolType::Variable);

    const Symbol* exported = find_symbol(r, "ErrConvertMapStringSlice");
    ASSERT_NE(exported, nullptr);
    EXPECT_EQ(exported->type, SymbolType::Variable);

    const Symbol* ok = find_symbol(r, "StatusOK");
    ASSERT_NE(ok, nullptr) << "grouped const members must be indexed";
    EXPECT_EQ(ok->type, SymbolType::Constant);
    const Symbol* fail = find_symbol(r, "StatusFail");
    ASSERT_NE(fail, nullptr);
    EXPECT_EQ(fail->type, SymbolType::Constant);
}

// Each name reports its OWN line. The declaration's span covers the whole
// block, so stamping every member with it would point a reader at `var (`
// for a symbol thirty lines down.
TEST(UnifiedExtractorTest, GoGroupedMembersCarryTheirOwnLines) {
    constexpr std::string_view kSource = R"(package main

var (
	alpha = 1

	beta = 2
)
)";
    auto tree = parse(Language::Go, kSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* alpha = find_symbol(r, "alpha");
    const Symbol* beta = find_symbol(r, "beta");
    ASSERT_NE(alpha, nullptr);
    ASSERT_NE(beta, nullptr);
    EXPECT_EQ(alpha->line, 4);
    EXPECT_EQ(beta->line, 6);
}

// Grouped `type ( ... )` blocks lost every member after the first: the scan
// stopped at the first type_spec, and the one it kept was stamped with the
// declaration's line rather than its own.
TEST(UnifiedExtractorTest, GoGroupedTypeBlock) {
    constexpr std::string_view kSource = R"(package main

type (
	Alpha struct{ N int }

	Beta interface{ Do() }
)
)";
    auto tree = parse(Language::Go, kSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* alpha = find_symbol(r, "Alpha");
    ASSERT_NE(alpha, nullptr);
    EXPECT_EQ(alpha->type, SymbolType::Struct);
    EXPECT_EQ(alpha->line, 4) << "its own line, not the `type (` line";

    const Symbol* beta = find_symbol(r, "Beta");
    ASSERT_NE(beta, nullptr) << "members after the first must survive";
    EXPECT_EQ(beta->type, SymbolType::Interface);
    EXPECT_EQ(beta->line, 6);
}

TEST(UnifiedExtractorTest, GoImports) {
    auto tree = parse(Language::Go, kGoSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kGoSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    ASSERT_FALSE(r.imports.empty());
    bool found_fmt = false;
    for (const auto& imp : r.imports) {
        if (imp.path == "fmt") found_fmt = true;
    }
    EXPECT_TRUE(found_fmt);
}

TEST(UnifiedExtractorTest, GoScopes) {
    auto tree = parse(Language::Go, kGoSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kGoSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // Should have at least a file-level scope
    bool has_file_scope = false;
    for (const auto& s : r.scopes) {
        if (s.type == ScopeType::File) has_file_scope = true;
    }
    EXPECT_TRUE(has_file_scope);

    // Should have function scopes
    int func_scopes = 0;
    for (const auto& s : r.scopes) {
        if (s.type == ScopeType::Function) func_scopes++;
    }
    EXPECT_GE(func_scopes, 1);
}

TEST(UnifiedExtractorTest, GoComplexity) {
    auto tree = parse(Language::Go, kGoSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kGoSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // The Greet method has an if statement, so complexity should be >= 2
    // kGoSrc declares Greet twice now: the interface SPEC (declaration_only)
    // and the implementation. Complexity belongs to the implementation.
    const Symbol* greet = nullptr;
    for (const auto& sym : r.symbols) {
        if (sym.name == "Greet" && !sym.declaration_only) greet = &sym;
    }
    ASSERT_NE(greet, nullptr);
    int cx = find_complexity(r, greet->line, greet->column);
    EXPECT_GE(cx, 2) << "Greet method should have complexity >= 2 (base + if)";

    // add function has no branching, complexity should be 1
    const Symbol* add_sym = find_symbol(r, "add");
    ASSERT_NE(add_sym, nullptr);
    int add_cx = find_complexity(r, add_sym->line, add_sym->column);
    EXPECT_EQ(add_cx, 1) << "add function should have complexity 1 (base only)";
}

TEST(UnifiedExtractorTest, PrototypesAndSignaturesAreDeclarations) {
    struct Case {
        Language language;
        const char* extension;
        const char* source;
        // name, kind, parameters, abstract
        std::vector<std::tuple<std::string, SymbolType, int, bool>> declared;
    };
    const Case cases[] = {
        {Language::Cpp, ".h",
         "class Edge;\n"
         "extern \"C\" { char* Name(int a, int b); }\n"
         "template <typename T> T Largest(T a, T b);\n"
         "typedef int (*Compare)(int);\nint (*hook)(int);\n"
         "struct Plan {\n"
         "  explicit Plan(int n);\n  virtual ~Plan();\n"
         "  virtual int cost() const = 0;\n"
         "  bool operator==(const Plan& o) const;\n"
         "  template <typename T> void keep(T x);\n"
         "  template <typename T> friend void lend(T x);\n"
         "  FRIEND_TEST(Suite, Case);\n  int (*done)(int);\n"
         "  void stop() { Plan other(left); }\n  int left;\n};\n"
         "void run() { struct V { void in(); }; int near(int); }\n",
         {{"Name", SymbolType::Function, 2, false},
          {"Largest", SymbolType::Function, 2, false},
          {"Plan", SymbolType::Constructor, 1, false},
          {"~Plan", SymbolType::Method, 0, false},
          {"cost", SymbolType::Method, 0, true},
          {"operator==", SymbolType::Method, 1, false},
          {"keep", SymbolType::Method, 1, false},
          {"lend", SymbolType::Function, 1, false},
          {"in", SymbolType::Method, 0, false}}},
        {Language::TypeScript, ".ts",
         "export function size(x: string): number;\n"
         "export function size(x: any): number { return 1; }\n"
         "interface Shape { area(): number }\n"
         "abstract class S {\n  abstract area(k: number): number;\n"
         "  grow(by: number): void;\n  grow(by: any): void {}\n}\n",
         {{"size", SymbolType::Function, 1, false},
          {"area", SymbolType::Method, 1, true},
          {"grow", SymbolType::Method, 1, false}}},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.extension);
        auto tree = parse(c.language, c.source);
        ASSERT_NE(tree.get(), nullptr);
        UnifiedExtractor ue;
        // The extractor keeps a view of the path.
        const std::string path = std::string("a") + c.extension;
        ue.init(c.source, 1, c.extension, path);
        ue.extract(tree.get());
        const auto r = ue.get_results();
        decltype(Case::declared) found;
        for (const auto& sym : r.symbols) {
            if (!sym.declaration_only) continue;
            found.emplace_back(sym.name, sym.type, sym.parameter_count,
                               sym.abstract_method);
        }
        EXPECT_EQ(found, c.declared);
        // A name that is declared is not used there.
        for (const auto& ref : r.references) {
            for (const auto& [name, kind, count, abstract] : c.declared) {
                EXPECT_FALSE(ref.type == ReferenceType::Usage &&
                             !ref.type_position && ref.referenced_name == name)
                    << name << " at line " << ref.line;
            }
        }
    }
}

TEST(UnifiedExtractorTest, GoReferences) {
    auto tree = parse(Language::Go, kGoSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kGoSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // Should have call references (fmt.Sprintf)
    int calls = count_refs(r, ReferenceType::Call);
    EXPECT_GE(calls, 1);
}

TEST(UnifiedExtractorTest, GoFields) {
    auto tree = parse(Language::Go, kGoSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kGoSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* name_field = find_symbol(r, "Name");
    ASSERT_NE(name_field, nullptr);
    EXPECT_EQ(name_field->type, SymbolType::Field);

    const Symbol* age_field = find_symbol(r, "Age");
    ASSERT_NE(age_field, nullptr);
    EXPECT_EQ(age_field->type, SymbolType::Field);
}

TEST(UnifiedExtractorTest, GoBlocks) {
    auto tree = parse(Language::Go, kGoSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kGoSource, 1, ".go", "main.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const BlockBoundary* add_block = find_block(r, "add");
    ASSERT_NE(add_block, nullptr);
    EXPECT_EQ(add_block->type, BlockType::Function);
}

// ---------------------------------------------------------------------------
// Python extraction tests
// ---------------------------------------------------------------------------

constexpr std::string_view kPythonSource = R"(import os
from pathlib import Path

class Animal:
    def __init__(self, name):
        self.name = name

    def speak(self):
        if self.name:
            return f"I am {self.name}"
        return "..."

class Dog(Animal):
    def speak(self):
        return "Woof!"

def greet(name):
    return f"Hello, {name}"

count = 0
)";

TEST(UnifiedExtractorTest, PythonFunctions) {
    auto tree = parse(Language::Python, kPythonSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kPythonSource, 2, ".py", "animals.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* greet = find_symbol(r, "greet");
    ASSERT_NE(greet, nullptr);
    EXPECT_EQ(greet->type, SymbolType::Function);
}

TEST(UnifiedExtractorTest, PythonClasses) {
    auto tree = parse(Language::Python, kPythonSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kPythonSource, 2, ".py", "animals.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* animal = find_symbol(r, "Animal");
    ASSERT_NE(animal, nullptr);
    EXPECT_EQ(animal->type, SymbolType::Class);

    const Symbol* dog = find_symbol(r, "Dog");
    ASSERT_NE(dog, nullptr);
    EXPECT_EQ(dog->type, SymbolType::Class);
}

TEST(UnifiedExtractorTest, PythonMethods) {
    auto tree = parse(Language::Python, kPythonSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kPythonSource, 2, ".py", "animals.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // Methods inside classes should be SymbolType::Method
    int methods = count_symbols(r, SymbolType::Method);
    EXPECT_GE(methods, 3)
        << "Should find __init__, speak (Animal), speak (Dog)";
}

TEST(UnifiedExtractorTest, PythonImports) {
    auto tree = parse(Language::Python, kPythonSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kPythonSource, 2, ".py", "animals.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    EXPECT_GE(r.imports.size(), 2u);
}

TEST(UnifiedExtractorTest, PythonInheritance) {
    auto tree = parse(Language::Python, kPythonSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kPythonSource, 2, ".py", "animals.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // Dog(Animal) should create an extends reference
    bool found_extends = false;
    for (const auto& ref : r.references) {
        if (ref.type == ReferenceType::Extends &&
            ref.referenced_name == "Animal") {
            found_extends = true;
        }
    }
    EXPECT_TRUE(found_extends) << "Should find extends reference to Animal";
}

TEST(UnifiedExtractorTest, PythonComplexity) {
    auto tree = parse(Language::Python, kPythonSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kPythonSource, 2, ".py", "animals.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // Animal.speak has an if statement -> complexity >= 2
    // Find it by checking all complexity entries
    bool found_complex = false;
    for (const auto& [key, cx] : r.complexity) {
        if (cx >= 2) found_complex = true;
    }
    EXPECT_TRUE(found_complex) << "Should find at least one function with complexity >= 2";
}

// ---------------------------------------------------------------------------
// Node type caching test
// ---------------------------------------------------------------------------

TEST(UnifiedExtractorTest, NodeTypeCaching) {
    // Parse a small Go file and verify extraction works
    // (node type caching is internal but verified by correct results)
    constexpr std::string_view src = "package main\nfunc hello() {}\n";
    auto tree = parse(Language::Go, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".go", "hello.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* hello = find_symbol(r, "hello");
    ASSERT_NE(hello, nullptr);
    EXPECT_EQ(hello->type, SymbolType::Function);
}

// ---------------------------------------------------------------------------
// Edge cases
// ---------------------------------------------------------------------------

TEST(UnifiedExtractorTest, NullTree) {
    UnifiedExtractor ue;
    ue.init("", 0, ".go", "empty.go");
    ue.extract(nullptr);
    auto r = ue.get_results();
    EXPECT_TRUE(r.symbols.empty());
    EXPECT_TRUE(r.blocks.empty());
}

TEST(UnifiedExtractorTest, ResetClearsState) {
    constexpr std::string_view src = "package main\nfunc hello() {}\n";
    auto tree = parse(Language::Go, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".go", "hello.go");
    ue.extract(tree.get());

    auto r1 = ue.get_results();
    EXPECT_FALSE(r1.symbols.empty());

    ue.reset();
    auto r2 = ue.get_results();
    EXPECT_TRUE(r2.symbols.empty());
    EXPECT_TRUE(r2.scopes.empty());
}

// ---------------------------------------------------------------------------
// TSX extraction tests
// ---------------------------------------------------------------------------

TEST(UnifiedExtractorTest, TsxRoutesToTsxGrammar) {
    Language lang{};
    ASSERT_TRUE(language_from_extension(".tsx", lang));
    EXPECT_EQ(lang, Language::Tsx);
    // .ts stays on the plain TypeScript grammar.
    ASSERT_TRUE(language_from_extension(".ts", lang));
    EXPECT_EQ(lang, Language::TypeScript);
}

TEST(UnifiedExtractorTest, TsxJsxSymbolsExtracted) {
    // JSX is invalid under the plain TypeScript grammar (the `<div>` reads
    // as a type assertion and the parse degrades to ERROR nodes); the TSX
    // grammar parses it cleanly and symbol extraction sees every function.
    constexpr std::string_view src = R"(
function App(): JSX.Element {
    return <div className="app"><span>hello</span></div>;
}

const Button = (props: { label: string }) => <button>{props.label}</button>;

function helper(x: number): number {
    return x * 2;
}
)";
    Language lang{};
    ASSERT_TRUE(language_from_extension(".tsx", lang));
    auto tree = parse(lang, src);
    ASSERT_NE(tree.get(), nullptr);
    EXPECT_FALSE(ts_node_has_error(ts_tree_root_node(tree.get())));

    UnifiedExtractor ue;
    ue.init(src, 1, ".tsx", "app.tsx");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* app = find_symbol(r, "App");
    ASSERT_NE(app, nullptr);
    EXPECT_EQ(app->type, SymbolType::Function);
    EXPECT_NE(find_symbol(r, "Button"), nullptr);
    EXPECT_NE(find_symbol(r, "helper"), nullptr);
}

// -- foreign_receiver marking -------------------------------------------------
// A method call through an object that is not self/this must carry
// foreign_receiver so the resolver never links it back to the calling symbol
// (the `size -> size` false-cycle class: DeletedFileTracker::size() calling
// flat_hash_set::size() resolved to itself by same-file name match).

const Reference* find_call_ref(const ExtractionResults& r,
                               std::string_view name_contains) {
    for (const auto& ref : r.references) {
        if (ref.type == ReferenceType::Call &&
            ref.referenced_name.find(name_contains) != std::string::npos)
            return &ref;
    }
    return nullptr;
}

TEST(UnifiedExtractorTest, CppMemberCallThroughFieldIsForeignReceiver) {
    constexpr std::string_view src = R"(
struct Tracker {
    Store files;
    int size() const { return files.size(); }
    int total() const { return size(); }
};
)";
    Language lang{};
    ASSERT_TRUE(language_from_extension(".cpp", lang));
    auto tree = parse(lang, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".cpp", "tracker.cpp");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // files.size(): explicit non-self receiver -> foreign.
    const Reference* member_call = find_call_ref(r, "size");
    ASSERT_NE(member_call, nullptr);
    EXPECT_TRUE(member_call->foreign_receiver);

    // size() bare call: no receiver -> not foreign (stays resolvable to the
    // sibling method / genuine recursion).
    bool found_bare = false;
    for (const auto& ref : r.references) {
        if (ref.type == ReferenceType::Call &&
            ref.referenced_name == "size" && !ref.foreign_receiver)
            found_bare = true;
    }
    EXPECT_TRUE(found_bare);
}

TEST(UnifiedExtractorTest, GoDirectRecursionIsNotForeignReceiver) {
    constexpr std::string_view src = R"(
package main

func fact(n int) int {
    if n <= 1 { return 1 }
    return fact(n - 1)
}
)";
    auto tree = parse(Language::Go, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".go", "fact.go");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Reference* rec = find_call_ref(r, "fact");
    ASSERT_NE(rec, nullptr);
    EXPECT_FALSE(rec->foreign_receiver);
}

TEST(UnifiedExtractorTest, PhpScopedCallsEmitReferences) {
    // self::/static:: qualify to the enclosing class (recursion stays
    // linkable); parent:: is a foreign receiver; Foo:: qualifies to Foo.
    // scoped_call_expression previously emitted NO reference at all.
    constexpr std::string_view src = R"(<?php
class Norm {
  public static function flatten($v) {
    return self::flatten($v);
  }
  public function run() {
    parent::run();
    Other::helper();
  }
}
)";
    Language lang{};
    ASSERT_TRUE(language_from_extension(".php", lang));
    auto tree = parse(lang, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".php", "norm.php");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Reference* self_call = find_call_ref(r, "flatten");
    ASSERT_NE(self_call, nullptr);
    EXPECT_FALSE(self_call->foreign_receiver);
    EXPECT_EQ(self_call->referenced_name, "Norm.flatten");

    const Reference* parent_call = find_call_ref(r, "run");
    ASSERT_NE(parent_call, nullptr);
    EXPECT_TRUE(parent_call->foreign_receiver);

    const Reference* scoped = find_call_ref(r, "helper");
    ASSERT_NE(scoped, nullptr);
    EXPECT_EQ(scoped->referenced_name, "Other.helper");
    // A class other than the enclosing one is a foreign receiver: without
    // this, Psr7\Utils::modifyRequest inside RedirectMiddleware's own
    // modifyRequest fell back to a bare-name self-match (fake recursion).
    EXPECT_TRUE(scoped->foreign_receiver);
}

// Symbol.visibility had no writer: every private method counted as exported
// API (guzzle claimed 360 exported vs ~202 actual public functions).
TEST(UnifiedExtractorTest, MethodVisibilityIsExtracted) {
    constexpr std::string_view php_src = R"(<?php
class C {
  public function pub() {}
  private function priv() {}
  protected function prot() {}
  function plain() {}
}
)";
    Language lang{};
    ASSERT_TRUE(language_from_extension(".php", lang));
    auto tree = parse(lang, php_src);
    ASSERT_NE(tree.get(), nullptr);
    UnifiedExtractor ue;
    ue.init(php_src, 1, ".php", "c.php");
    ue.extract(tree.get());
    auto r = ue.get_results();
    EXPECT_EQ(find_symbol(r, "pub")->visibility, SymbolVisibility::Public);
    EXPECT_EQ(find_symbol(r, "priv")->visibility, SymbolVisibility::Private);
    EXPECT_EQ(find_symbol(r, "prot")->visibility,
              SymbolVisibility::Protected);
    EXPECT_EQ(find_symbol(r, "plain")->visibility,
              SymbolVisibility::Default);

    constexpr std::string_view cs_src = R"(
class S {
    private void Hidden() {}
    public void Shown() {}
}
)";
    Language cs{};
    ASSERT_TRUE(language_from_extension(".cs", cs));
    auto cstree = parse(cs, cs_src);
    ASSERT_NE(cstree.get(), nullptr);
    UnifiedExtractor ue2;
    ue2.init(cs_src, 1, ".cs", "s.cs");
    ue2.extract(cstree.get());
    auto r2 = ue2.get_results();
    EXPECT_EQ(find_symbol(r2, "Hidden")->visibility,
              SymbolVisibility::Private);
    EXPECT_EQ(find_symbol(r2, "Shown")->visibility, SymbolVisibility::Public);
}

TEST(UnifiedExtractorTest, RustVisibilityAndTestModules) {
    // Rust: no `pub` is crate-private; pub(crate) is internal; anything in
    // `mod tests` is test scaffolding (ripgrep audit: cfg(test) helpers
    // dominated entry points/smells because everything counted exported).
    constexpr std::string_view src = R"(
pub fn shown() {}
fn hidden() {}
pub(crate) fn internal_fn() {}
mod tests {
    pub fn helper() {}
}
)";
    Language lang{};
    ASSERT_TRUE(language_from_extension(".rs", lang));
    auto tree = parse(lang, src);
    ASSERT_NE(tree.get(), nullptr);
    UnifiedExtractor ue;
    ue.init(src, 1, ".rs", "lib.rs");
    ue.extract(tree.get());
    auto r = ue.get_results();
    EXPECT_EQ(find_symbol(r, "shown")->visibility, SymbolVisibility::Public);
    EXPECT_EQ(find_symbol(r, "hidden")->visibility, SymbolVisibility::Private);
    EXPECT_EQ(find_symbol(r, "internal_fn")->visibility,
              SymbolVisibility::Internal);
    EXPECT_EQ(find_symbol(r, "helper")->visibility, SymbolVisibility::Private);
    // Scaffold marker: mod-tests and #[cfg(test)] items carry it; production
    // items don't (it gates LOAD BEARING / smells / vocabulary).
    EXPECT_TRUE(find_symbol(r, "helper")->test_scaffold);
    EXPECT_FALSE(find_symbol(r, "shown")->test_scaffold);
    EXPECT_FALSE(find_symbol(r, "hidden")->test_scaffold);
}

TEST(UnifiedExtractorTest, RustCfgTestAttributeMarksScaffold) {
    constexpr std::string_view src = R"(
#[cfg(test)]
fn fixture_only() {}
fn real_fn() {}
)";
    Language lang{};
    ASSERT_TRUE(language_from_extension(".rs", lang));
    auto tree = parse(lang, src);
    ASSERT_NE(tree.get(), nullptr);
    UnifiedExtractor ue;
    ue.init(src, 1, ".rs", "lib.rs");
    ue.extract(tree.get());
    auto r = ue.get_results();
    EXPECT_TRUE(find_symbol(r, "fixture_only")->test_scaffold);
    EXPECT_FALSE(find_symbol(r, "real_fn")->test_scaffold);
}

TEST(UnifiedExtractorTest, PySuperAndJsBuiltinCallsAreForeign) {
    // super().__call__ delegates to the PARENT class — never recursion;
    // Array.isArray is a builtin — never the local isArray.
    constexpr std::string_view py = R"(
class App:
    def __call__(self):
        return super().__call__()
)";
    Language pylang{};
    ASSERT_TRUE(language_from_extension(".py", pylang));
    auto pytree = parse(pylang, py);
    ASSERT_NE(pytree.get(), nullptr);
    UnifiedExtractor ue;
    ue.init(py, 1, ".py", "app.py");
    ue.extract(pytree.get());
    auto r = ue.get_results();
    const Reference* call = find_call_ref(r, "__call__");
    ASSERT_NE(call, nullptr);
    EXPECT_TRUE(call->foreign_receiver);

    constexpr std::string_view js =
        "const isArray = (v) => Array.isArray(v);\n";
    Language jslang{};
    ASSERT_TRUE(language_from_extension(".js", jslang));
    auto jstree = parse(jslang, js);
    ASSERT_NE(jstree.get(), nullptr);
    UnifiedExtractor ue2;
    ue2.init(js, 1, ".js", "u.js");
    ue2.extract(jstree.get());
    auto r2 = ue2.get_results();
    const Reference* jcall = find_call_ref(r2, "isArray");
    ASSERT_NE(jcall, nullptr);
    EXPECT_TRUE(jcall->foreign_receiver);
}

TEST(UnifiedExtractorTest, PhpScopedCallToOtherClassSameNameIsForeign) {
    constexpr std::string_view src = R"(<?php
class RedirectMiddleware {
  public function modifyRequest($request) {
    return Utils::modifyRequest($request);
  }
}
)";
    Language lang{};
    ASSERT_TRUE(language_from_extension(".php", lang));
    auto tree = parse(lang, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".php", "rm.php");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Reference* call = find_call_ref(r, "modifyRequest");
    ASSERT_NE(call, nullptr);
    EXPECT_TRUE(call->foreign_receiver);
    EXPECT_EQ(call->referenced_name, "Utils.modifyRequest");
}

TEST(UnifiedExtractorTest, CsharpThisCallIsNotForeignReceiver) {
    constexpr std::string_view src = R"(
class Svc {
    void Run() { this.Step(); other.Step(); }
    void Step() {}
    Svc other;
}
)";
    Language lang{};
    ASSERT_TRUE(language_from_extension(".cs", lang));
    auto tree = parse(lang, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".cs", "svc.cs");
    ue.extract(tree.get());
    auto r = ue.get_results();

    bool this_call_not_foreign = false, other_call_foreign = false;
    for (const auto& ref : r.references) {
        if (ref.type != ReferenceType::Call) continue;
        if (ref.referenced_name.find("Step") == std::string::npos) continue;
        if (ref.foreign_receiver)
            other_call_foreign = true;
        else
            this_call_not_foreign = true;
    }
    EXPECT_TRUE(this_call_not_foreign);
    EXPECT_TRUE(other_call_foreign);
}

// The same shape in every language: a loop holding `if (a && b && c)`, an
// else-if with an if inside it, and an else. Cognitive: loop 1, if 2, the one
// `&&` run 1, else-if 1, inner if 3, else 1 = 9; three levels deep.
TEST(CognitiveComplexity, SameScoreInEveryGrammar) {
    struct Case {
        const char* name;
        Language lang;
        const char* ext;
        const char* src;
    };
    const Case cases[] = {
        {"go", Language::Go, ".go",
         "package p\nfunc f(a, b, c, d, e bool) {\n for a {\n  if a && b && c "
         "{\n  } else if d {\n   if e {\n   }\n  } else {\n  }\n }\n}\n"},
        {"js", Language::JavaScript, ".js",
         "function f(a, b, c, d, e) {\n while (a) {\n  if (a && b && c) {\n  "
         "} else if (d) {\n   if (e) {}\n  } else {}\n }\n}\n"},
        {"ts", Language::TypeScript, ".ts",
         "function f(a: any, d: any, e: any) {\n do {\n  if (a && a && a) {\n "
         " } else if (d) {\n   if (e) {}\n  } else {}\n } while (a);\n}\n"},
        {"python", Language::Python, ".py",
         "def f(a, b, c, d, e):\n    while a:\n        if a and b and c:\n     "
         "       pass\n        elif d:\n            if e:\n                "
         "pass\n        else:\n            pass\n"},
        {"rust", Language::Rust, ".rs",
         "fn f(a: bool, d: bool, e: bool) {\n loop {\n  if a && a && a {\n  } "
         "else if d {\n   if e {}\n  } else {}\n }\n}\n"},
        {"java", Language::Java, ".java",
         "class C {\n void f(boolean a, boolean d, boolean e, int[] xs) {\n  "
         "for (int x : xs) {\n   if (a && a && a) {\n   } else if (d) {\n    "
         "if (e) {}\n   } else {}\n  }\n }\n}\n"},
        {"csharp", Language::CSharp, ".cs",
         "class C {\n void F(bool a, bool d, bool e) {\n  while (a) {\n   if "
         "(a && a && a) {\n   } else if (d) {\n    if (e) {}\n   } else {}\n  "
         "}\n }\n}\n"},
        {"php elseif", Language::PHP, ".php",
         "<?php\nfunction f($a, $d, $e) {\n while ($a) {\n  if ($a && $a && "
         "$a) {\n  } elseif ($d) {\n   if ($e) {}\n  } else {}\n }\n}\n"},
        {"php else if", Language::PHP, ".php",
         "<?php\nfunction f($a, $d, $e) {\n while ($a) {\n  if ($a && $a && "
         "$a) {\n  } else if ($d) {\n   if ($e) {}\n  } else {}\n }\n}\n"},
        {"ruby", Language::Ruby, ".rb",
         "def f(a, d, e)\n  while a\n    if a && a && a\n      x\n    elsif d\n"
         "      if e\n        x\n      end\n    else\n      x\n    end\n  "
         "end\nend\n"},
        {"kotlin", Language::Kotlin, ".kt",
         "fun f(a: Boolean, d: Boolean, e: Boolean) {\n while (a) {\n  if (a "
         "&& a && a) {\n  } else if (d) {\n   if (e) {}\n  } else {}\n }\n}\n"},
        {"cpp", Language::Cpp, ".cpp",
         "void f(bool a, bool d, bool e) {\n while (a) {\n  if (a && a && a) "
         "{\n  } else if (d) {\n   if (e) {}\n  } else {}\n }\n}\n"},
        {"zig", Language::Zig, ".zig",
         "fn f(a: bool, d: bool, e: bool) void {\n while (a) {\n  if (a and a "
         "and a) {\n  } else if (d) {\n   if (e) {}\n  } else {}\n }\n}\n"},
    };
    for (const Case& c : cases) {
        auto tree = parse(c.lang, c.src);
        ASSERT_NE(tree, nullptr) << c.name;
        UnifiedExtractor ue;
        const std::string path = std::string("case") + c.ext;  // kept: a view
        ue.init(c.src, 1, c.ext, path);
        ue.extract(tree.get());
        const auto r = ue.get_results();
        ASSERT_EQ(r.complexity.size(), 1u) << c.name;
        ASSERT_EQ(r.shapes.size(), 1u) << c.name;
        EXPECT_EQ(r.shapes[0].cognitive, 9) << c.name;
        EXPECT_EQ(r.shapes[0].max_nesting, 3) << c.name;
    }
}

}  // namespace

// ===========================================================================
// C/C++ locals + parameters (previously the extractor gap that left
// get_context's variable_context empty for every C++ symbol)
// ===========================================================================

constexpr std::string_view kCppLocalsSource = R"cpp(
int global_counter = 0;

int compute(int base,
            const char* label) {
    int total = base;
    int scratch;
    double* rate = nullptr;
    for (int i = 0; i < 3; ++i) total += i;
    return total;
}

void prototype_only(int unused_param);

struct Holder {
    int member_field;
};
)cpp";

TEST(UnifiedExtractorTest, CppLocalsAndParametersExtracted) {
    auto tree = parse(Language::Cpp, kCppLocalsSource);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(kCppLocalsSource, 1, ".cpp", "locals.cpp");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // Parameters: both, including the one on a wrapped signature line.
    const Symbol* base = find_symbol(r, "base");
    ASSERT_NE(base, nullptr);
    EXPECT_EQ(base->type, SymbolType::Variable);
    const Symbol* label = find_symbol(r, "label");
    ASSERT_NE(label, nullptr);
    EXPECT_EQ(label->type, SymbolType::Variable);

    // Initialized, uninitialized, and pointer locals.
    for (const char* name : {"total", "scratch", "rate", "i"}) {
        const Symbol* sym = find_symbol(r, name);
        ASSERT_NE(sym, nullptr) << name;
        EXPECT_EQ(sym->type, SymbolType::Variable) << name;
    }

    // Prototype parameters must NOT become symbols (a header full of
    // declarations would scatter Variables through class scopes).
    EXPECT_EQ(find_symbol(r, "unused_param"), nullptr);

    // Parameter marker scopes (trap 6d): a Variable-type scope named after
    // each parameter, so wrapped-signature parameters classify as
    // parameters, not locals.
    int param_marker_scopes = 0;
    for (const auto& sc : r.scopes) {
        if (sc.type == ScopeType::Variable &&
            (sc.name == "base" || sc.name == "label")) {
            ++param_marker_scopes;
        }
    }
    EXPECT_EQ(param_marker_scopes, 2);

    // Locals carry honest positions inside the function span.
    const Symbol* compute = find_symbol(r, "compute");
    ASSERT_NE(compute, nullptr);
    const Symbol* total = find_symbol(r, "total");
    EXPECT_GT(total->line, compute->line);
    EXPECT_LT(total->line, compute->end_line);
}

// ---------------------------------------------------------------------------
// Local type env must survive a nested function/arrow/closure: entering the
// nested function swaps in a fresh env, and EXITING it must restore the
// enclosing one. Before the fix the env was cleared on entry and never
// restored, so every receiver-typed call after the nested function degraded
// to a bare name / foreign_receiver.
// ---------------------------------------------------------------------------

TEST(JsExtractor, ReceiverTypeSurvivesNestedArrow) {
    constexpr std::string_view src = R"(
class Foo { bar() {} }
class A {
    m(p: Foo) {
        [1].forEach(x => x);
        p.bar();
    }
}
)";
    auto tree = parse(Language::TypeScript, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".ts", "a.ts");
    ue.extract(tree.get());
    auto r = ue.get_results();

    EXPECT_NE(find_call_ref(r, "Foo.bar"), nullptr);
}

TEST(PythonExtractor, ReceiverTypeSurvivesNestedDef) {
    constexpr std::string_view src = R"(
class Foo:
    def bar(self):
        pass

class A:
    def m(self, p: Foo):
        def inner():
            pass
        p.bar()
)";
    auto tree = parse(Language::Python, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".py", "a.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    EXPECT_NE(find_call_ref(r, "Foo.bar"), nullptr);
}

TEST(RustExtractor, ReceiverTypeSurvivesNestedFn) {
    constexpr std::string_view src = R"(
struct Foo;
impl Foo { fn bar(&self) {} }
struct A;
impl A {
    fn m(&self, p: Foo) {
        fn inner() {}
        p.bar();
    }
}
)";
    auto tree = parse(Language::Rust, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".rs", "a.rs");
    ue.extract(tree.get());
    auto r = ue.get_results();

    EXPECT_NE(find_call_ref(r, "Foo.bar"), nullptr);
}

TEST(PhpExtractor, ReceiverTypeSurvivesNestedFunction) {
    constexpr std::string_view src = R"(<?php
class Foo { public function bar() {} }
class A {
    public function m() {
        $p = new Foo();
        function inner() {}
        $p->bar();
    }
}
)";
    auto tree = parse(Language::PHP, src);
    if (!tree) GTEST_SKIP() << "PHP parser unavailable";

    UnifiedExtractor ue;
    ue.init(src, 1, ".php", "a.php");
    ue.extract(tree.get());
    auto r = ue.get_results();

    EXPECT_NE(find_call_ref(r, "Foo.bar"), nullptr);
}

TEST(KotlinExtractor, ReceiverTypeSurvivesNestedFunction) {
    // `p` is a CLASS PROPERTY, so only kotlin_property_types_ carries its
    // type into m(); the local `class Inner` clears that env on entry and
    // must restore it on exit or `p.bar()` loses its receiver type. The
    // local `fun inner` likewise swaps the local var env.
    constexpr std::string_view src = R"(
class Foo { fun bar() {} }
class A {
    val p = Foo()
    fun m() {
        fun inner() {}
        class Inner
        p.bar()
    }
}
)";
    auto tree = parse(Language::Kotlin, src);
    if (!tree) GTEST_SKIP() << "Kotlin parser unavailable";

    UnifiedExtractor ue;
    ue.init(src, 1, ".kt", "a.kt");
    ue.extract(tree.get());
    auto r = ue.get_results();

    EXPECT_NE(find_call_ref(r, "Foo.bar"), nullptr);
}

TEST(ZigExtractor, ReceiverTypeSurvivesNestedContainerFn) {
    // A local container's `fn` is a nested function_declaration: entering it
    // swaps the local type env, and `p.bar()` after it must still resolve.
    constexpr std::string_view src = R"(
const Foo = struct { pub fn bar(self: *Foo) void {} };
fn outer(p: *Foo) void {
    const Inner = struct { fn zap() void {} };
    p.bar();
}
)";
    auto tree = parse(Language::Zig, src);
    if (!tree) GTEST_SKIP() << "Zig parser unavailable";

    UnifiedExtractor ue;
    ue.init(src, 1, ".zig", "a.zig");
    ue.extract(tree.get());
    auto r = ue.get_results();

    EXPECT_NE(find_call_ref(r, "Foo.bar"), nullptr);
}

// ---------------------------------------------------------------------------
// Recursion depth guard: visit_node is recursive, so a pathologically deep
// expression (a 20k-term a+a+... chain parses into a 20k-deep binary tree)
// would overflow the indexer thread's stack. The extractor must prune past a
// depth limit, flag the truncation in the results, and still extract every
// symbol outside the pruned subtree.
// ---------------------------------------------------------------------------

TEST(UnifiedExtractorTest, DeepExpressionDoesNotOverflowStack) {
    std::string src = "def deep():\n    x = a";
    for (int i = 0; i < 20000; ++i) src += " + a";
    src += "\n\ndef after():\n    pass\n";

    auto tree = parse(Language::Python, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(std::string_view(src), 1, ".py", "deep.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    EXPECT_NE(find_symbol(r, "deep"), nullptr);
    EXPECT_NE(find_symbol(r, "after"), nullptr);
    EXPECT_TRUE(r.depth_limit_hit);
}

TEST(UnifiedExtractorTest, ADeepDestructuringPatternStopsAtTheDepthLimit) {
    constexpr int kDepth = 100000;
    const std::string source = "const " + std::string(kDepth, '[') + "x" +
                               std::string(kDepth, ']') + " = y;\n";
    auto tree = parse(Language::JavaScript, source);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(std::string_view(source), 1, ".js", "deep.js");
    ue.extract(tree.get());
    auto r = ue.get_results();
    EXPECT_TRUE(r.depth_limit_hit);
}

TEST(UnifiedExtractorTest, ShallowCodeDoesNotTripDepthGuard) {
    constexpr std::string_view src = "def f():\n    return 1 + 2 + 3\n";
    auto tree = parse(Language::Python, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".py", "flat.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    EXPECT_NE(find_symbol(r, "f"), nullptr);
    EXPECT_FALSE(r.depth_limit_hit);
}

// ---------------------------------------------------------------------------
// Method vs Function classification must follow the node's actual parentage,
// not a flag spanning the whole class subtree: a Python def nested inside a
// method is a Function, and a C++ function_definition inside a class/struct
// body is a Method.
// ---------------------------------------------------------------------------

TEST(UnifiedExtractorTest, PythonNestedDefIsFunctionNotMethod) {
    constexpr std::string_view src = R"(
class A:
    def m(self):
        def inner():
            pass
        inner()
)";
    auto tree = parse(Language::Python, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".py", "a.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* m = find_symbol(r, "m");
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(m->type, SymbolType::Method);
    const Symbol* inner = find_symbol(r, "inner");
    ASSERT_NE(inner, nullptr);
    EXPECT_EQ(inner->type, SymbolType::Function);
}

TEST(UnifiedExtractorTest, PythonDecoratedMethodStaysMethod) {
    constexpr std::string_view src = R"(
class B:
    @property
    def x(self):
        return 1
)";
    auto tree = parse(Language::Python, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".py", "b.py");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* x = find_symbol(r, "x");
    ASSERT_NE(x, nullptr);
    EXPECT_EQ(x->type, SymbolType::Method);
}

TEST(UnifiedExtractorTest, CppInClassFunctionDefinitionIsMethod) {
    constexpr std::string_view src = R"(
struct S {
    void m() {}
    int n() { return 1; }
};

void free_fn() {}
)";
    auto tree = parse(Language::Cpp, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".cpp", "s.cpp");
    ue.extract(tree.get());
    auto r = ue.get_results();

    const Symbol* m = find_symbol(r, "m");
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(m->type, SymbolType::Method);
    const Symbol* n = find_symbol(r, "n");
    ASSERT_NE(n, nullptr);
    EXPECT_EQ(n->type, SymbolType::Method);
    const Symbol* free_fn = find_symbol(r, "free_fn");
    ASSERT_NE(free_fn, nullptr);
    EXPECT_EQ(free_fn->type, SymbolType::Function);
}

TEST(UnifiedExtractorTest, InitResetsAllPerFileState) {
    // One extractor reused across two files (the parser-pool contract):
    // init() must reset every per-file collection — symbols, references,
    // scopes, handled_nodes_, local_var_types_, lines_ — or file 2 inherits
    // file 1's output.
    constexpr std::string_view src1 = R"(
class Foo { bar() {} }
function helper() {}
function f() { let x = new Foo(); x.bar(); helper(); }
)";
    auto tree1 = parse(Language::JavaScript, src1);
    ASSERT_NE(tree1.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src1, 1, ".js", "a.js");
    ue.extract(tree1.get());
    auto r1 = ue.get_results();
    ASSERT_NE(find_symbol(r1, "helper"), nullptr);
    ASSERT_FALSE(r1.references.empty());

    constexpr std::string_view src2 = "function g() { h(); }\n";
    auto tree2 = parse(Language::JavaScript, src2);
    ASSERT_NE(tree2.get(), nullptr);
    ue.init(src2, 2, ".js", "b.js");
    ue.extract(tree2.get());
    auto r2 = ue.get_results();

    EXPECT_NE(find_symbol(r2, "g"), nullptr);
    EXPECT_EQ(find_symbol(r2, "helper"), nullptr);
    EXPECT_EQ(find_symbol(r2, "Foo"), nullptr);
    for (const auto& ref : r2.references) {
        EXPECT_NE(ref.referenced_name, "helper");
        EXPECT_EQ(ref.referenced_name.find("Foo"), std::string::npos)
            << ref.referenced_name;
        EXPECT_EQ(ref.file_id, 2u);
    }
    for (const auto& sym : r2.symbols) {
        EXPECT_EQ(sym.file_id, 2u) << sym.name;
    }
}

// Name and line of every symbol of `type` in `src`, in order.
std::vector<std::pair<std::string, int>> symbols_of(Language lang,
                                                    std::string_view ext,
                                                    std::string_view src,
                                                    SymbolType type) {
    auto tree = parse(lang, src);
    UnifiedExtractor ue;
    ue.init(src, 1, ext, "a");
    ue.extract(tree.get());
    std::vector<std::pair<std::string, int>> out;
    for (const Symbol& s : ue.get_results().symbols) {
        if (s.type == type) out.emplace_back(s.name, s.line);
    }
    return out;
}

using NamedLines = std::vector<std::pair<std::string, int>>;

TEST(UnifiedExtractorTest, PythonSelfAttributeIsAFieldWhereFirstAssigned) {
    constexpr std::string_view src = R"(class Session:
    limit = 10
    if True:
        mode = "r"

    def __init__(self, other):
        self.user = None
        self.limit = 5
        self.mode = "w"
        self.host, (self.port, *self.rest) = other
        self.first = self.second = 0
        self.typed: int
        self.user = other.user
        other.foreign = 1
        self.a.b = 2
        self.items[0] = 3
        self.count += 1

    def open(self):
        self.late = 1
        self.name = "x"
        def retry():
            self.retries = 1

    @property
    def name(self):
        return self.late

    class Inner:
        def set(self):
            self.user = 1

    def close(self):
        self.closed = True
        self.late = 2


def patch(self):
    self.outside = 1
)";
    EXPECT_EQ(symbols_of(Language::Python, ".py", src, SymbolType::Field),
              (NamedLines{{"user", 7},
                          {"host", 10},
                          {"port", 10},
                          {"rest", 10},
                          {"first", 11},
                          {"second", 11},
                          {"typed", 12},
                          {"late", 20},
                          {"retries", 23},
                          {"user", 31},
                          {"closed", 34}}));
}

TEST(UnifiedExtractorTest, PythonSelfAttributeIsUsedEverywhereButThere) {
    constexpr std::string_view src = R"(class A:
    def __init__(self):
        self.user = None
        self.user = 1
        print(self.user)
)";
    auto tree = parse(Language::Python, src);
    UnifiedExtractor ue;
    ue.init(src, 1, ".py", "a.py");
    ue.extract(tree.get());
    std::vector<int> lines;
    for (const Reference& ref : ue.get_results().references) {
        if (ref.referenced_name == "user") lines.push_back(ref.line);
    }
    EXPECT_EQ(lines, (std::vector<int>{4, 5}));
}

constexpr std::string_view kObjectLiteral = R"(const door = {
  open() { return 1; },
  close: () => 2,
  run: function () { return 3; },
  gen: function* () {},
  'on-key': async (a, b) => a,
  [computed]: () => 4,
  ['literal']: () => 4,
  size: 5,
  alias: open,
  wrapped: wrap(() => 6),
  inner: { deep: () => 7 },
};
)";

TEST(UnifiedExtractorTest, AFunctionInAnObjectLiteralIsAMethod) {
    const NamedLines want = {{"open", 2},   {"close", 3},  {"run", 4},
                             {"gen", 5},    {"on-key", 6}, {"deep", 12}};
    EXPECT_EQ(symbols_of(Language::TypeScript, ".ts", kObjectLiteral,
                         SymbolType::Method),
              want);
    EXPECT_EQ(symbols_of(Language::JavaScript, ".js", kObjectLiteral,
                         SymbolType::Method),
              want);
}

TEST(UnifiedExtractorTest, AFunctionInAnObjectLiteralHasItsFacts) {
    constexpr std::string_view src = R"(const door = {
  /** Shuts it. */
  close: (hard, slow) => { if (hard) { return 1; } return 2; },
};
)";
    auto tree = parse(Language::TypeScript, src);
    UnifiedExtractor ue;
    ue.init(src, 1, ".ts", "a.ts");
    ue.extract(tree.get());
    const auto r = ue.get_results();
    const Symbol* close = find_symbol(r, "close");
    ASSERT_NE(close, nullptr);
    EXPECT_EQ(close->parameter_count, 2);
    EXPECT_NE(find_block(r, "close"), nullptr);
    EXPECT_EQ(find_complexity(r, close->line, close->column), 2);
    const auto [signature, doc] =
        ue.lookup_declaration(close->line, close->column);
    EXPECT_EQ(signature, "close: (hard, slow) =>");
    EXPECT_EQ(doc, "/** Shuts it. */");
}

// ---------------------------------------------------------------------------
// GoogleTest: `TEST(Suite, Case) {...}` parses as a function called TEST
// ---------------------------------------------------------------------------

constexpr std::string_view kGoogleTests = R"(#include <gtest/gtest.h>
namespace {
TEST(Store, Opens) { if (ready()) { open(); } }
TEST_F(StoreTest, Closes) { close(); }
TEST_P(StoreParam,
       Reads) { read(); }
TYPED_TEST(StoreTyped, Writes) { write(); }
TYPED_TEST_P(StoreTypedParam, Clears) { clear(); }
TEST(Store, Opens) { open(); }
int helper(int a, int b) { return a + b; }
}
)";

TEST(UnifiedExtractorTest, AGoogleTestIsNamedBySuiteAndCase) {
    // One symbol for each definition, and the two of one name on their lines.
    EXPECT_EQ(symbols_of(Language::Cpp, ".cpp", kGoogleTests,
                         SymbolType::Function),
              (NamedLines{{"Store.Opens", 3},
                          {"StoreTest.Closes", 4},
                          {"StoreParam.Reads", 5},
                          {"StoreTyped.Writes", 7},
                          {"StoreTypedParam.Clears", 8},
                          {"Store.Opens", 9},
                          {"helper", 10}}));
}

TEST(UnifiedExtractorTest, AGoogleTestHasOneNameInEveryResult) {
    auto tree = parse(Language::Cpp, kGoogleTests);
    SideEffectAnalyzer effects("generic");
    UnifiedExtractor ue;
    ue.init(kGoogleTests, 1, ".cpp", "a_test.cpp");
    ue.set_side_effect_sink(&effects);
    ue.extract(tree.get());
    const auto r = ue.get_results();
    for (const auto& sym : r.symbols) {
        if (sym.type != SymbolType::Function) continue;
        EXPECT_NE(find_block(r, sym.name), nullptr) << sym.name;
        EXPECT_TRUE(std::any_of(r.scopes.begin(), r.scopes.end(),
                                [&](const ScopeInfo& scope) {
                                    return scope.name == sym.name &&
                                           scope.start_line == sym.line;
                                }))
            << sym.name;
        EXPECT_TRUE(std::any_of(effects.results().begin(),
                                effects.results().end(),
                                [&](const auto& result) {
                                    return result.second.function_name ==
                                               sym.name &&
                                           result.second.start_line == sym.line;
                                }))
            << sym.name << " at " << sym.line;
    }
}

TEST(UnifiedExtractorTest, OnlyATestMacroWithTwoNamesIsRenamed) {
    constexpr std::string_view src = R"(void Test(Suite, Case) {}
void TEST(Suite suite, Case one) {}
TEST(Suite) {}
TEST(Suite, Case, Extra) {}
BENCHMARK_F(Suite, Case) {}
)";
    EXPECT_EQ(symbols_of(Language::Cpp, ".cpp", src, SymbolType::Function),
              (NamedLines{{"Test", 1},
                          {"TEST", 2},
                          {"TEST", 3},
                          {"TEST", 4},
                          {"BENCHMARK_F", 5}}));
}

}  // namespace lci::parser
