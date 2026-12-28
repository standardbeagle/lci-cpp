#include <lci/config.h>
#include <lci/core/semantic_annotator.h>
#include <lci/idcodec.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/handlers_core.h>
#include <lci/mcp/handlers_explore.h>
#include <lci/mcp/handlers_side_effects.h>
#include <lci/semantic/fuzzy_matcher.h>
#include <lci/semantic/name_splitter.h>
#include <lci/semantic/stemmer.h>
#include <lci/semantic/synonym_table.h>
#include <lci/symbol.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "unique_temp.h"

namespace lci {
namespace {

// -- NameSplitter tests -------------------------------------------------------

struct SplitCase {
    std::string input;
    std::vector<std::string> expected;
};

class NameSplitterTest : public ::testing::TestWithParam<SplitCase> {};

TEST_P(NameSplitterTest, SplitsCorrectly) {
    NameSplitter splitter;
    auto result = splitter.split(GetParam().input);
    EXPECT_EQ(result, GetParam().expected) << "Input: " << GetParam().input;
}

INSTANTIATE_TEST_SUITE_P(ScopeResolution, NameSplitterTest, ::testing::Values(
    SplitCase{"FileIntegrator::integrate", {"file", "integrator", "integrate"}},
    SplitCase{"Client::browse_file", {"client", "browse", "file"}},
    SplitCase{"ns::Klass::method", {"ns", "klass", "method"}}
));

INSTANTIATE_TEST_SUITE_P(Basic, NameSplitterTest, ::testing::Values(
    SplitCase{"", {}},
    SplitCase{"simple", {"simple"}},
    SplitCase{"Simple", {"simple"}},
    SplitCase{"SIMPLE", {"simple"}}
));

INSTANTIATE_TEST_SUITE_P(CamelCase, NameSplitterTest, ::testing::Values(
    SplitCase{"camelCase", {"camel", "case"}},
    SplitCase{"getUserName", {"get", "user", "name"}},
    SplitCase{"createTable", {"create", "table"}},
    SplitCase{"parseJSON", {"parse", "json"}}
));

INSTANTIATE_TEST_SUITE_P(PascalCase, NameSplitterTest, ::testing::Values(
    SplitCase{"PascalCase", {"pascal", "case"}},
    SplitCase{"GetUserName", {"get", "user", "name"}},
    SplitCase{"CreateTable", {"create", "table"}},
    SplitCase{"ParseJSON", {"parse", "json"}}
));

INSTANTIATE_TEST_SUITE_P(Acronyms, NameSplitterTest, ::testing::Values(
    SplitCase{"HTTPServer", {"http", "server"}},
    SplitCase{"XMLParser", {"xml", "parser"}},
    SplitCase{"JSONData", {"json", "data"}},
    SplitCase{"HTTPSConnection", {"https", "connection"}},
    SplitCase{"XMLHttpRequest", {"xml", "http", "request"}},
    SplitCase{"IDGenerator", {"id", "generator"}},
    SplitCase{"URLPath", {"url", "path"}}
));

INSTANTIATE_TEST_SUITE_P(SnakeCase, NameSplitterTest, ::testing::Values(
    SplitCase{"snake_case", {"snake", "case"}},
    SplitCase{"get_user_name", {"get", "user", "name"}},
    SplitCase{"create_table", {"create", "table"}},
    SplitCase{"parse_json", {"parse", "json"}}
));

INSTANTIATE_TEST_SUITE_P(ScreamingSnake, NameSplitterTest, ::testing::Values(
    SplitCase{"SCREAMING_SNAKE_CASE", {"screaming", "snake", "case"}},
    SplitCase{"GET_USER_NAME", {"get", "user", "name"}},
    SplitCase{"CREATE_TABLE", {"create", "table"}}
));

INSTANTIATE_TEST_SUITE_P(KebabCase, NameSplitterTest, ::testing::Values(
    SplitCase{"kebab-case", {"kebab", "case"}},
    SplitCase{"get-user-name", {"get", "user", "name"}},
    SplitCase{"create-table", {"create", "table"}}
));

INSTANTIATE_TEST_SUITE_P(DotNotation, NameSplitterTest, ::testing::Values(
    SplitCase{"dot.notation", {"dot", "notation"}},
    SplitCase{"java.util.ArrayList", {"java", "util", "array", "list"}},
    SplitCase{"com.example.MyClass", {"com", "example", "my", "class"}}
));

INSTANTIATE_TEST_SUITE_P(PathNotation, NameSplitterTest, ::testing::Values(
    SplitCase{"path/to/file", {"path", "to", "file"}},
    SplitCase{"src/main/java", {"src", "main", "java"}}
));

INSTANTIATE_TEST_SUITE_P(Mixed, NameSplitterTest, ::testing::Values(
    SplitCase{"get_userName", {"get", "user", "name"}},
    SplitCase{"http_ServerName", {"http", "server", "name"}},
    SplitCase{"parse-JSONData", {"parse", "json", "data"}}
));

INSTANTIATE_TEST_SUITE_P(Numbers, NameSplitterTest, ::testing::Values(
    SplitCase{"version2", {"version", "2"}},
    SplitCase{"v2Parser", {"v", "2", "parser"}},
    SplitCase{"parse2XML", {"parse", "2", "xml"}},
    SplitCase{"base64Encode", {"base", "64", "encode"}}
));

INSTANTIATE_TEST_SUITE_P(EdgeCases, NameSplitterTest, ::testing::Values(
    SplitCase{"a", {"a"}},
    SplitCase{"A", {"a"}},
    SplitCase{"_leading", {"leading"}},
    SplitCase{"trailing_", {"trailing"}},
    SplitCase{"__double__underscore__", {"double", "underscore"}},
    SplitCase{"Mixed__Case__Style", {"mixed", "case", "style"}}
));

INSTANTIATE_TEST_SUITE_P(Complex, NameSplitterTest, ::testing::Values(
    SplitCase{"AbstractHTTPSConnectionPoolManager",
              {"abstract", "https", "connection", "pool", "manager"}},
    SplitCase{"IUserAuthenticationService",
              {"i", "user", "authentication", "service"}},
    SplitCase{"__init__", {"init"}},
    SplitCase{"MAX_RETRY_COUNT", {"max", "retry", "count"}}
));

TEST(NameSplitterTest, CacheHit) {
    NameSplitter splitter;
    auto first = splitter.split("getUserName");
    auto second = splitter.split("getUserName");
    EXPECT_EQ(first, second);
}

TEST(NameSplitterTest, SplitToSet) {
    NameSplitter splitter;
    auto result = splitter.split_to_set("getUserName");
    EXPECT_TRUE(result.count("get"));
    EXPECT_TRUE(result.count("user"));
    EXPECT_TRUE(result.count("name"));
    EXPECT_EQ(result.size(), 3u);
}

// -- Stemmer tests ------------------------------------------------------------

TEST(StemmerTest, DisabledReturnsOriginal) {
    auto s = Stemmer::disabled();
    EXPECT_EQ(s.stem("running"), "running");
    EXPECT_EQ(s.stem("authentication"), "authentication");
}

TEST(StemmerTest, ExcludedWordsNotStemmed) {
    Stemmer s(true, "porter2", 3, {"api", "db", "uri"});
    EXPECT_EQ(s.stem("api"), "api");
    EXPECT_EQ(s.stem("db"), "db");
    EXPECT_TRUE(s.is_excluded("api"));
}

TEST(StemmerTest, MinLengthRespected) {
    Stemmer s(true, "porter2", 5, {});
    EXPECT_EQ(s.stem("run"), "run");
    // Word meeting min length should be stemmed.
    EXPECT_NE(s.stem("running"), "running");
}

TEST(StemmerTest, Porter2KnownStems) {
    // Test key Porter2 outputs matching Go surgebase/porter2.
    EXPECT_EQ(porter2_stem("running"), "run");
    EXPECT_EQ(porter2_stem("runs"), "run");
    EXPECT_EQ(porter2_stem("search"), "search");
    EXPECT_EQ(porter2_stem("searching"), "search");
    EXPECT_EQ(porter2_stem("searches"), "search");
    EXPECT_EQ(porter2_stem("function"), "function");
    EXPECT_EQ(porter2_stem("functions"), "function");
    EXPECT_EQ(porter2_stem("process"), "process");
    EXPECT_EQ(porter2_stem("processing"), "process");
}

TEST(StemmerTest, StemAll) {
    Stemmer s(true, "porter2", 3, {});
    auto result = s.stem_all({"running", "searching", "process"});
    EXPECT_EQ(result.size(), 3u);
    EXPECT_EQ(result[0], "run");
    EXPECT_EQ(result[1], "search");
    EXPECT_EQ(result[2], "process");
}

TEST(StemmerTest, StemAndGroup) {
    Stemmer s(true, "porter2", 3, {});
    auto groups = s.stem_and_group({"run", "running", "runs", "search", "searching"});
    EXPECT_TRUE(groups.count("run"));
    EXPECT_TRUE(groups.count("search"));
    EXPECT_GE(groups["run"].size(), 2u);
}

// Three-way byte-equivalence: libstemmer (via lci::porter2_stem) ==
// Go surgebase/porter2 (output.txt is surgebase's own committed acceptance
// output) == lci::Stemmer (which wraps libstemmer). The fixture is the
// canonical 29,417-word Snowball English voc.txt/output.txt — see
// tests/data/porter2_fixture/README.md for the audit trail.
//
// Per acceptance #2 of the libstemmer integration task: any single
// divergence is a test failure.
TEST(PorterFixtureTest, ThreeWayByteEquivalence) {
    std::filesystem::path fixture_dir =
        std::filesystem::path(LCI_TESTS_SOURCE_DIR) / "data" / "porter2_fixture";
    std::ifstream voc(fixture_dir / "voc.txt");
    std::ifstream out(fixture_dir / "output.txt");
    ASSERT_TRUE(voc.is_open()) << "missing " << (fixture_dir / "voc.txt");
    ASSERT_TRUE(out.is_open()) << "missing " << (fixture_dir / "output.txt");

    std::string in_word, expected;
    size_t line = 0;
    size_t mismatches = 0;
    constexpr size_t kMaxReportedMismatches = 10;
    while (std::getline(voc, in_word) && std::getline(out, expected)) {
        ++line;
        std::string actual = porter2_stem(in_word);
        if (actual != expected) {
            if (mismatches < kMaxReportedMismatches) {
                ADD_FAILURE() << "line " << line
                              << " input='" << in_word
                              << "' expected='" << expected
                              << "' actual='" << actual << "'";
            }
            ++mismatches;
        }
    }
    EXPECT_EQ(mismatches, 0u) << mismatches << " divergences in " << line << " words";
    EXPECT_EQ(line, 29417u) << "fixture should be exactly 29,417 lines";
}

TEST(PorterFixtureTest, StemmerClassMatchesFreeFunction) {
    // lci::Stemmer must produce the same output as the free porter2_stem
    // for words past the min_length threshold and not in the exclusion set.
    // This guarantees the Stemmer class doesn't introduce drift on top of
    // the libstemmer wrapper.
    Stemmer s(true, "porter2", 1, {});
    std::filesystem::path fixture_dir =
        std::filesystem::path(LCI_TESTS_SOURCE_DIR) / "data" / "porter2_fixture";
    std::ifstream voc(fixture_dir / "voc.txt");
    ASSERT_TRUE(voc.is_open());

    std::string word;
    size_t mismatches = 0;
    while (std::getline(voc, word)) {
        if (word.empty()) continue;
        if (s.stem(word) != porter2_stem(word)) ++mismatches;
    }
    EXPECT_EQ(mismatches, 0u);
}

// -- FuzzyMatcher tests -------------------------------------------------------

TEST(FuzzyMatcherTest, ExactMatchReturns1) {
    FuzzyMatcher fm(true, 0.8, "jaro-winkler");
    EXPECT_DOUBLE_EQ(fm.similarity("hello", "hello"), 1.0);
}

TEST(FuzzyMatcherTest, EmptyStringReturns0) {
    FuzzyMatcher fm(true, 0.8, "jaro-winkler");
    EXPECT_DOUBLE_EQ(fm.similarity("", "hello"), 0.0);
    EXPECT_DOUBLE_EQ(fm.similarity("hello", ""), 0.0);
}

TEST(FuzzyMatcherTest, SimilarStringsAboveThreshold) {
    FuzzyMatcher fm(true, 0.8, "jaro-winkler");
    // "search" vs "serach" (transposition) should be above threshold.
    double sim = fm.similarity("search", "serach");
    EXPECT_GT(sim, 0.8);
    EXPECT_TRUE(fm.match("search", "serach"));
}

TEST(FuzzyMatcherTest, DissimilarStringsBelowThreshold) {
    FuzzyMatcher fm(true, 0.8, "jaro-winkler");
    double sim = fm.similarity("apple", "zebra");
    EXPECT_LT(sim, 0.8);
    EXPECT_FALSE(fm.match("apple", "zebra"));
}

TEST(FuzzyMatcherTest, DisabledExactOnly) {
    FuzzyMatcher fm(false, 0.8, "jaro-winkler");
    EXPECT_TRUE(fm.match("hello", "hello"));
    EXPECT_FALSE(fm.match("hello", "helo"));
}

TEST(FuzzyMatcherTest, LevenshteinAlgorithm) {
    FuzzyMatcher fm(true, 0.7, "levenshtein");
    double sim = fm.similarity("kitten", "sitting");
    EXPECT_GT(sim, 0.4);
    EXPECT_LT(sim, 1.0);
}

TEST(FuzzyMatcherTest, FindMatchesSorted) {
    FuzzyMatcher fm(true, 0.7, "jaro-winkler");
    auto matches = fm.find_matches("search",
        {"search", "serach", "searching", "apple", "sarch"});
    EXPECT_GE(matches.size(), 1u);
    // First match should be the most similar.
    EXPECT_EQ(matches[0].term, "search");
}

// -- SynonymTable tests -------------------------------------------------------

TEST(SynonymTableTest, BuildDefaultIsNonEmptyAndDisjoint) {
    auto table = SynonymTable::build_default();
    EXPECT_FALSE(table.empty());
    EXPECT_GT(table.group_count(), 0u);
    // Disjoint: a word in one group is not in any other. Sample a few.
    EXPECT_TRUE(table.in_same_group("delete", "remove"));
    EXPECT_TRUE(table.in_same_group("delete", "erase"));
    EXPECT_FALSE(table.in_same_group("delete", "add"));
}

TEST(SynonymTableTest, SynonymsOfReturnsGroupMinusSelf) {
    auto table = SynonymTable::build_default();
    auto syns = table.synonyms_of("login");
    // Group is {login, signin, authenticate} -> minus self == 2 members.
    EXPECT_EQ(syns.size(), 2u);
    bool has_signin = false, has_login = false;
    for (const auto& s : syns) {
        if (s == "signin") has_signin = true;
        if (s == "login") has_login = true;
    }
    EXPECT_TRUE(has_signin);
    EXPECT_FALSE(has_login);  // self excluded
}

TEST(SynonymTableTest, InSameGroupSymmetryAndSelfExclusion) {
    auto table = SynonymTable::build_default();
    EXPECT_TRUE(table.in_same_group("signin", "login"));
    EXPECT_TRUE(table.in_same_group("login", "signin"));
    EXPECT_FALSE(table.in_same_group("login", "login"));  // self
}

TEST(SynonymTableTest, UnknownWordEmpty) {
    auto table = SynonymTable::build_default();
    EXPECT_TRUE(table.synonyms_of("zzzznotaword").empty());
    EXPECT_FALSE(table.in_same_group("zzzznotaword", "login"));
}

TEST(SynonymTableTest, BuildFromOpsAddsNewGroup) {
    std::vector<SynonymOp> ops = {
        {SynonymOp::Kind::Group, {"foo", "bar", "baz"}}};
    auto result = SynonymTable::build_from_ops(ops);
    ASSERT_TRUE(result.has_value());
    EXPECT_TRUE(result.value().in_same_group("foo", "bar"));
    EXPECT_TRUE(result.value().in_same_group("bar", "baz"));
    // Built-in groups still present (no clear-all).
    EXPECT_TRUE(result.value().in_same_group("delete", "remove"));
}

TEST(SynonymTableTest, BuildFromOpsOverridesViaSharedWord) {
    // A group sharing a word with a built-in group replaces that built-in.
    std::vector<SynonymOp> ops = {
        {SynonymOp::Kind::Group, {"get", "fetch"}}};  // 'get' is built-in
    auto result = SynonymTable::build_from_ops(ops);
    ASSERT_TRUE(result.has_value());
    EXPECT_TRUE(result.value().in_same_group("get", "fetch"));
    // 'load'/'read' were in the built-in get-group; override drops them.
    EXPECT_FALSE(result.value().in_same_group("get", "load"));
}

TEST(SynonymTableTest, BuildFromOpsClearRemovesGroup) {
    std::vector<SynonymOp> ops = {
        {SynonymOp::Kind::Clear, {"update"}}};
    auto result = SynonymTable::build_from_ops(ops);
    ASSERT_TRUE(result.has_value());
    EXPECT_FALSE(result.value().in_same_group("update", "modify"));
    // Other built-ins untouched.
    EXPECT_TRUE(result.value().in_same_group("delete", "remove"));
}

TEST(SynonymTableTest, BuildFromOpsClearAllDropsBuiltins) {
    std::vector<SynonymOp> ops = {
        {SynonymOp::Kind::ClearAll, {}},
        {SynonymOp::Kind::Group, {"foo", "bar"}}};
    auto result = SynonymTable::build_from_ops(ops);
    ASSERT_TRUE(result.has_value());
    EXPECT_FALSE(result.value().in_same_group("delete", "remove"));
    EXPECT_TRUE(result.value().in_same_group("foo", "bar"));
}

TEST(SynonymTableTest, BuildFromOpsRejectsOneWordGroup) {
    std::vector<SynonymOp> ops = {{SynonymOp::Kind::Group, {"lonely"}}};
    auto result = SynonymTable::build_from_ops(ops);
    EXPECT_FALSE(result.has_value());
}

TEST(SynonymTableTest, BuildFromOpsRejectsDuplicateWordAcrossGroups) {
    std::vector<SynonymOp> ops = {
        {SynonymOp::Kind::Group, {"foo", "bar"}},
        {SynonymOp::Kind::Group, {"foo", "qux"}}};  // 'foo' twice
    auto result = SynonymTable::build_from_ops(ops);
    EXPECT_FALSE(result.has_value());
}

TEST(SynonymTableTest, BuildFromOpsRejectsMisplacedClearAll) {
    std::vector<SynonymOp> ops = {
        {SynonymOp::Kind::Group, {"foo", "bar"}},
        {SynonymOp::Kind::ClearAll, {}}};  // not first
    auto result = SynonymTable::build_from_ops(ops);
    EXPECT_FALSE(result.has_value());
}

// -- SemanticAnnotator comment-span scoping (ANA-3) ---------------------------
//
// `@lci:` must be honoured only inside a real comment. A string literal that
// happens to contain the marker (this repo's own tests, docs, fixtures) is
// DATA, not an annotation; treating it as one mints false labels that seed the
// side-effect propagator and let entry_signatures report confidence=annotated.

namespace {

Symbol make_symbol(const std::string& name, int line) {
    Symbol sym;
    sym.name = name;
    sym.line = line;
    sym.column = 0;
    sym.type = SymbolType::Function;
    return sym;
}

SymbolID key_for(int line) {
    return static_cast<SymbolID>(1) << 32 |
           static_cast<SymbolID>(line) << 16;
}

}  // namespace

// Criterion 1a: a marker inside a string literal is not an annotation.
TEST(SemanticAnnotatorTest, StringLiteralMarkerIsNotAnnotation) {
    SemanticAnnotator sa;
    std::string content =
        "// decoy above\n"
        "const char* s = \"@lci:labels[fake]\";\n"
        "void f() {}\n";

    // Symbols are 1-indexed: the `void f` declaration is on line 3.
    sa.extract_annotations(1, "f.cpp", content, {make_symbol("f", 3)});

    EXPECT_EQ(sa.get_annotation(1, key_for(3)), nullptr);
    EXPECT_TRUE(sa.get_symbols_by_label("fake").empty());
    EXPECT_TRUE(sa.get_symbols_by_label("decoy").empty());
    EXPECT_EQ(sa.total_annotations(), 0);
}

TEST(SemanticAnnotatorTest, AnAnnotationAboveAttributesBelongsToTheSymbol) {
    SemanticAnnotator sa;
    std::string content =
        "// @lci:labels[entry]\n"
        "[Fact]\n"
        "[Trait(\"a\", \"b\")]\n"
        "public void Runs() { }\n"
        "// @lci:labels[field]\n"
        "@Inject Clock clock;\n"
        "void next() { }\n";
    sa.extract_annotations(1, "f.cs", content,
                           {make_symbol("Runs", 4), make_symbol("next", 7)});
    EXPECT_NE(sa.get_annotation(1, key_for(4)), nullptr);
    EXPECT_EQ(sa.get_annotation(1, key_for(7)), nullptr);
}

// Criterion 1b: the comment form of the same marker IS an annotation.
TEST(SemanticAnnotatorTest, CommentMarkerIsAnnotation) {
    SemanticAnnotator sa;
    std::string content =
        "// @lci:labels[pure]\n"
        "void f() {}\n";

    sa.extract_annotations(1, "f.cpp", content, {make_symbol("f", 2)});

    auto* ann = sa.get_annotation(1, key_for(2));
    ASSERT_NE(ann, nullptr);
    ASSERT_EQ(ann->labels.size(), 1u);
    EXPECT_EQ(ann->labels[0], "pure");
}

// Criterion 3: a real comment annotation is still recognised in each of
// C++, Python and JS (all three must survive the string-literal restriction).
TEST(SemanticAnnotatorTest, CommentAnnotationRecognisedInCppPythonJs) {
    {
        SemanticAnnotator sa;
        sa.extract_annotations(1, "a.cpp", "// @lci:labels[cpp]\nvoid a() {}\n",
                               {make_symbol("a", 2)});
        EXPECT_FALSE(sa.get_symbols_by_label("cpp").empty());
    }
    {
        SemanticAnnotator sa;
        sa.extract_annotations(1, "b.py", "# @lci:labels[py]\ndef b():\n    pass\n",
                               {make_symbol("b", 2)});
        EXPECT_FALSE(sa.get_symbols_by_label("py").empty());
    }
    {
        SemanticAnnotator sa;
        sa.extract_annotations(1, "c.js", "// @lci:labels[js]\nfunction c() {}\n",
                               {make_symbol("c", 2)});
        EXPECT_FALSE(sa.get_symbols_by_label("js").empty());
    }
}

// Criterion 1a (block-comment / string coexistence): a `//` marker on a code
// line is a trailing comment and counts; the literal on the same line does not.
TEST(SemanticAnnotatorTest, TrailingStringMarkerNotAnnotation) {
    SemanticAnnotator sa;
    std::string content =
        "const char* s = \"@lci:pure\"; // @lci:labels[real]\n"
        "void f() {}\n";

    sa.extract_annotations(1, "f.cpp", content, {make_symbol("f", 2)});

    auto* ann = sa.get_annotation(1, key_for(2));
    ASSERT_NE(ann, nullptr);
    EXPECT_EQ(ann->labels.size(), 1u);
    EXPECT_EQ(ann->labels[0], "real");
}

// A `*`-leading CODE line whose marker is inside a string is not a
// block-comment continuation and must not mint a label.
TEST(SemanticAnnotatorTest, StarDerefStringMarkerNotAnnotation) {
    SemanticAnnotator sa;
    std::string content =
        "*hint = \"@lci:labels[fake]\";\n"
        "void f() {}\n";

    sa.extract_annotations(1, "f.cpp", content, {make_symbol("f", 2)});

    EXPECT_TRUE(sa.get_symbols_by_label("fake").empty());
    EXPECT_EQ(sa.total_annotations(), 0);
}

// A genuine ` * @lci:...` block-comment continuation is still recognised.
TEST(SemanticAnnotatorTest, BlockCommentContinuationIsAnnotation) {
    SemanticAnnotator sa;
    std::string content =
        "/*\n"
        " * @lci:labels[cont]\n"
        " */\n"
        "void f() {}\n";

    sa.extract_annotations(1, "f.cpp", content, {make_symbol("f", 4)});

    EXPECT_FALSE(sa.get_symbols_by_label("cont").empty());
}

// -- semantic_annotations object-id emission (MCP-14) -------------------------
//
// The handler used to emit the annotator's internal symbol_id (the position
// key `annotation_key(file_id, line, column)`) as a decimal string. No other
// tool accepts that value: get_context and inspect_symbol both decode their
// id/object_id argument with the base-63 object-id codec. Emit the real
// EnhancedSymbol id encoded with encode_symbol_id so agents can chain tools.

class SemanticAnnotationsObjectIdTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = lci::test::unique_temp_dir("lci_sem_ann_oid_");
        std::filesystem::create_directories(dir_);
        {
            std::ofstream out(dir_ / "handler.go");
            out << "package main\n\n"
                   "// @lci:labels[api,public]\n"
                   "// @lci:category[endpoint]\n"
                   "func handleRequest() {}\n";
        }
        Config config;
        config.project.root = dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        ASSERT_TRUE(indexer_->index_directory(dir_.string()));
        annotator_ = std::make_unique<SemanticAnnotator>();
        ASSERT_GE(annotator_->populate_from_index(*indexer_), 1);
    }

    void TearDown() override {
        annotator_.reset();
        indexer_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    nlohmann::json query_label(const std::string& label) const {
        nlohmann::json params;
        params["label"] = label;
        auto result = mcp::handle_semantic_annotations(params, *annotator_, nullptr,
                                                  indexer_.get());
        EXPECT_FALSE(result.is_error) << result.text;
        return nlohmann::json::parse(result.text);
    }

    std::filesystem::path dir_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<SemanticAnnotator> annotator_;
};

// Criterion 1: the emitted id round-trips through get_context {id}.
TEST_F(SemanticAnnotationsObjectIdTest, EmittedIdRoundTripsThroughGetContext) {
    auto out = query_label("api");
    ASSERT_EQ(out["total_count"].get<int>(), 1) << out.dump();
    const auto& ann = out["annotations"][0];
    ASSERT_TRUE(ann.contains("id")) << out.dump();
    const std::string id = ann["id"].get<std::string>();
    ASSERT_FALSE(id.empty()) << out.dump();

    nlohmann::json params;
    params["id"] = id;
    auto result = mcp::handle_get_context(params, *indexer_);
    ASSERT_FALSE(result.is_error) << result.text;
    auto ctx = nlohmann::json::parse(result.text);
    ASSERT_EQ(ctx["count"].get<int>(), 1) << result.text;
    ASSERT_FALSE(ctx["contexts"].empty()) << result.text;
    EXPECT_EQ(ctx["contexts"][0]["symbol_name"].get<std::string>(),
              "handleRequest")
        << result.text;
}

// Criterion 1: the emitted id resolves through inspect_symbol {id}.
TEST_F(SemanticAnnotationsObjectIdTest, EmittedIdResolvesThroughInspectSymbol) {
    auto out = query_label("api");
    ASSERT_EQ(out["total_count"].get<int>(), 1) << out.dump();
    const std::string id = out["annotations"][0]["id"].get<std::string>();
    ASSERT_FALSE(id.empty());

    nlohmann::json params;
    params["id"] = id;
    auto result = mcp::handle_inspect_symbol(params, *indexer_);
    ASSERT_FALSE(result.is_error) << result.text;
    auto json = nlohmann::json::parse(result.text);
    ASSERT_EQ(json["count"].get<int>(), 1) << result.text;
    EXPECT_EQ(json["symbols"][0]["name"].get<std::string>(), "handleRequest")
        << result.text;
}

// Criterion 2: the raw decimal symbol_id field is gone.
TEST_F(SemanticAnnotationsObjectIdTest, NoRawDecimalSymbolIdField) {
    auto out = query_label("api");
    ASSERT_EQ(out["total_count"].get<int>(), 1) << out.dump();
    EXPECT_FALSE(out["annotations"][0].contains("symbol_id")) << out.dump();
}

}  // anonymous namespace
}  // namespace lci
