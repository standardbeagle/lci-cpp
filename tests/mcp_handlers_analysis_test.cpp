#include <gtest/gtest.h>

#include <lci/analysis/codebase_intelligence.h>
#include <lci/analysis/error_handling_analyzer.h>
#include <lci/analysis/side_effect_analyzer.h>
#include <lci/config.h>
#include <lci/core/graph_propagator.h>
#include <lci/core/semantic_annotator.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/handlers_analysis.h>
#include <lci/mcp/handlers_side_effects.h>
#include <lci/mcp/insight_model.h>
#include <lci/mcp/runtime.h>
#include <lci/mcp/server.h>

#include <nlohmann/json.hpp>

#include "portable_env.h"
#include "test_git.h"
#include "unique_temp.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

namespace lci {
namespace mcp {
namespace {

// =============================================================================
// Semantic annotations handler tests
// =============================================================================

class SemanticAnnotationsTest : public ::testing::Test {
  protected:
    void SetUp() override {
        annotator_ = std::make_unique<SemanticAnnotator>();

        // Create symbols with @lci annotations
        Symbol sym1;
        sym1.name = "handleRequest";
        sym1.type = SymbolType::Function;
        sym1.file_id = FileID{1};
        sym1.line = 4;
        sym1.end_line = 20;
        symbols_.push_back(sym1);

        Symbol sym2;
        sym2.name = "processData";
        sym2.type = SymbolType::Function;
        sym2.file_id = FileID{1};
        sym2.line = 26;
        sym2.end_line = 40;
        symbols_.push_back(sym2);

        std::string content =
            "// @lci:labels[api,public]\n"
            "// @lci:category[endpoint]\n"
            "// @lci:tags[team=backend]\n"
            "func handleRequest() {}\n"
            "\n"
            "// some other code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// more code\n"
            "// @lci:labels[internal,worker]\n"
            "// @lci:category[processing]\n"
            "func processData() {}\n";

        annotator_->extract_annotations(FileID{1}, "handler.go", content,
                                        symbols_);
    }

    std::unique_ptr<SemanticAnnotator> annotator_;
    std::vector<Symbol> symbols_;
};

TEST_F(SemanticAnnotationsTest, RequiresLabelOrCategory) {
    nlohmann::json params;
    auto result = handle_semantic_annotations(params, *annotator_, nullptr);
    EXPECT_TRUE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    EXPECT_TRUE(json["error"].get<std::string>().find("label") !=
                std::string::npos);
}

TEST_F(SemanticAnnotationsTest, QueryByLabel) {
    nlohmann::json params;
    params["label"] = "api";
    auto result = handle_semantic_annotations(params, *annotator_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    EXPECT_TRUE(json.contains("annotations"));
    EXPECT_TRUE(json.contains("total_count"));
}

TEST_F(SemanticAnnotationsTest, QueryByLabelFindsMatches) {
    nlohmann::json params;
    params["label"] = "api";
    auto result = handle_semantic_annotations(params, *annotator_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    int total = json["total_count"].get<int>();
    EXPECT_GE(total, 1);
    if (total > 0) {
        auto& first = json["annotations"][0];
        EXPECT_EQ(first["symbol_name"].get<std::string>(), "handleRequest");
    }
}

TEST_F(SemanticAnnotationsTest, QueryByNonexistentLabelReturnsEmpty) {
    nlohmann::json params;
    params["label"] = "nonexistent_label_xyz";
    auto result = handle_semantic_annotations(params, *annotator_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    EXPECT_EQ(json["total_count"].get<int>(), 0);
}

// Fail loud (Karpathy #6): the fixture HAS annotations, so an unknown label
// gets the "no match, index holds N" hint (not the "no annotations at all"
// variant) so the caller knows the label was wrong, not the corpus empty.
TEST_F(SemanticAnnotationsTest, QueryByNonexistentLabelEmitsHint) {
    nlohmann::json params;
    params["label"] = "nonexistent_label_xyz";
    auto result = handle_semantic_annotations(params, *annotator_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    ASSERT_TRUE(json.contains("hint"));
    auto hint = json["hint"].get<std::string>();
    EXPECT_NE(hint.find("matched"), std::string::npos);
    EXPECT_NE(hint.find("annotated symbol"), std::string::npos);
}

TEST_F(SemanticAnnotationsTest, MaxResultsClamps) {
    nlohmann::json params;
    params["label"] = "api";
    params["max_results"] = 1;
    auto result = handle_semantic_annotations(params, *annotator_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    EXPECT_LE(json["total_count"].get<int>(), 1);
}

TEST_F(SemanticAnnotationsTest, CategoryAloneIsValid) {
    nlohmann::json params;
    params["category"] = "endpoint";
    auto result = handle_semantic_annotations(params, *annotator_, nullptr);
    EXPECT_FALSE(result.is_error);
}

TEST_F(SemanticAnnotationsTest, CategoryQueryFindsMatches) {
    // Verify the category branch actually returns annotated symbols
    // (was previously a comment-only stub).
    nlohmann::json params;
    params["category"] = "endpoint";
    auto result = handle_semantic_annotations(params, *annotator_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    int total = json["total_count"].get<int>();
    EXPECT_GE(total, 1);
    bool found = false;
    for (const auto& a : json["annotations"]) {
        if (a.value("symbol_name", "") == "handleRequest") {
            EXPECT_EQ(a.value("category", ""), "endpoint");
            found = true;
        }
    }
    EXPECT_TRUE(found);
}

TEST_F(SemanticAnnotationsTest, GetSymbolsByCategoryDirect) {
    auto syms = annotator_->get_symbols_by_category("processing");
    ASSERT_EQ(syms.size(), 1u);
    EXPECT_EQ(syms[0]->name, "processData");
    EXPECT_EQ(syms[0]->annotation.category, "processing");
}

TEST_F(SemanticAnnotationsTest, GetSymbolsByCategoryUnknownReturnsEmpty) {
    auto syms = annotator_->get_symbols_by_category("does-not-exist");
    EXPECT_TRUE(syms.empty());
}

// PopulateFromIndex test: build a real MasterIndex on a tiny temp project
// with @lci: annotations, run populate, assert annotations land.
TEST(SemanticAnnotatorIntegration, PopulateFromIndexLoadsAnnotations) {
    namespace fs = std::filesystem;
    auto tmp = lci::test::unique_temp_dir("lci_populate_test_");
    fs::create_directories(tmp);

    // Cleanup at scope end
    struct Cleanup {
        fs::path p;
        ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); }
    } _{tmp};

    {
        std::ofstream f(tmp / "main.go");
        f << "// @lci:labels[handler,api]\n"
          << "// @lci:category[mcp-api]\n"
          << "func handleRequest() {}\n"
          << "\n"
          << "func main() {}\n";
    }

    Config cfg;
    cfg.project.root = tmp.string();
    MasterIndex idx(cfg);
    ASSERT_TRUE(idx.index_directory(tmp.string()));

    SemanticAnnotator ann;
    int processed = ann.populate_from_index(idx);
    EXPECT_GE(processed, 1);

    auto by_label = ann.get_symbols_by_label("handler");
    ASSERT_FALSE(by_label.empty());
    EXPECT_EQ(by_label[0]->name, "handleRequest");

    auto by_cat = ann.get_symbols_by_category("mcp-api");
    ASSERT_FALSE(by_cat.empty());
    EXPECT_EQ(by_cat[0]->name, "handleRequest");
    EXPECT_EQ(by_cat[0]->annotation.category, "mcp-api");
}

// A label propagated through the call graph lists the symbols that INHERIT
// it as result rows of their own. Pre-fix the propagated labels were only
// attached to rows the direct-annotation query had already produced, so a
// caller that inherits `critical` from its callee never appeared, and
// include_direct=false always returned nothing.
class SemanticAnnotationsPropagationTest : public ::testing::Test {
  protected:
    void SetUp() override {
        tmp_ = lci::test::unique_temp_dir("lci_semprop_test_");
        std::filesystem::create_directories(tmp_);
        {
            std::ofstream f(tmp_ / "main.go");
            f << "package main\n\n"
              << "// @lci:labels[critical]\n"
              << "func chargeCard() int { return 1 }\n\n"
              << "func checkout() int { return chargeCard() }\n\n"
              << "func unrelated() int { return 2 }\n";
        }
        cfg_.project.root = tmp_.string();
        idx_ = std::make_unique<MasterIndex>(cfg_);
        ASSERT_TRUE(idx_->index_directory(tmp_.string()));
        runtime_ = std::make_unique<mcp::McpRuntime>(*idx_);
        runtime_->warmup(*idx_);
    }
    void TearDown() override {
        runtime_.reset();
        idx_.reset();
        std::error_code ec;
        std::filesystem::remove_all(tmp_, ec);
    }
    nlohmann::json query(nlohmann::json params) {
        auto result = handle_semantic_annotations(
            params, runtime_->annotator, &runtime_->propagator, idx_.get());
        EXPECT_FALSE(result.is_error) << result.text;
        return nlohmann::json::parse(result.text);
    }
    static const nlohmann::json* row(const nlohmann::json& j,
                                     std::string_view name) {
        for (const auto& a : j["annotations"]) {
            if (a.value("symbol_name", "") == name) return &a;
        }
        return nullptr;
    }

    std::filesystem::path tmp_;
    Config cfg_;
    std::unique_ptr<MasterIndex> idx_;
    std::unique_ptr<mcp::McpRuntime> runtime_;
};

TEST_F(SemanticAnnotationsPropagationTest, CallerInheritingLabelIsListed) {
    auto j = query({{"label", "critical"}});
    const auto* direct = row(j, "chargeCard");
    ASSERT_NE(direct, nullptr) << j.dump(2);
    EXPECT_TRUE(direct->contains("direct_labels")) << j.dump(2);

    const auto* inherited = row(j, "checkout");
    ASSERT_NE(inherited, nullptr) << j.dump(2);
    EXPECT_FALSE(inherited->contains("direct_labels")) << j.dump(2);
    ASSERT_TRUE(inherited->contains("propagated_labels")) << j.dump(2);
    const auto& pl = (*inherited)["propagated_labels"][0];
    EXPECT_EQ(pl["label"], "critical");
    EXPECT_EQ(pl["hops"], 1);
    EXPECT_EQ(pl["source_name"], "chargeCard");
    EXPECT_TRUE(inherited->contains("id")) << j.dump(2);

    EXPECT_EQ(row(j, "unrelated"), nullptr) << j.dump(2);
    EXPECT_EQ(j["total_count"], 2) << j.dump(2);
}

TEST_F(SemanticAnnotationsPropagationTest, PropagatedOnlyExcludesDirect) {
    auto j = query({{"label", "critical"}, {"include_direct", false}});
    EXPECT_EQ(row(j, "chargeCard"), nullptr) << j.dump(2);
    EXPECT_NE(row(j, "checkout"), nullptr) << j.dump(2);
    EXPECT_EQ(j["total_count"], 1) << j.dump(2);
}

TEST_F(SemanticAnnotationsPropagationTest, DirectOnlyExcludesPropagated) {
    auto j = query({{"label", "critical"}, {"include_propagated", false}});
    EXPECT_NE(row(j, "chargeCard"), nullptr) << j.dump(2);
    EXPECT_EQ(row(j, "checkout"), nullptr) << j.dump(2);
    EXPECT_EQ(j["total_count"], 1) << j.dump(2);
}

// min_strength filters propagated rows by their propagated strength; it never
// removes a direct annotation (which has no strength of its own to compare).
TEST_F(SemanticAnnotationsPropagationTest, MinStrengthFiltersPropagatedRows) {
    auto j = query({{"label", "critical"}, {"min_strength", 1.5}});
    EXPECT_NE(row(j, "chargeCard"), nullptr) << j.dump(2);
    EXPECT_EQ(row(j, "checkout"), nullptr) << j.dump(2);
}

// side_effects file mode accepts file_id (the id search and browse_file emit)
// as an exact alternative to file_path. Same real index + warmed runtime.
class SideEffectsFileIdTest : public SemanticAnnotationsPropagationTest {
  protected:
    ToolResult file_mode(nlohmann::json params) {
        params["mode"] = "file";
        return handle_side_effects(params, runtime_->side_effects, idx_.get());
    }
    int main_go_id() {
        return static_cast<int>(idx_->path_to_id((tmp_ / "main.go").string()));
    }
};

TEST_F(SideEffectsFileIdTest, FileIdSelectsTheFile) {
    ASSERT_NE(main_go_id(), 0);
    auto result = file_mode({{"file_id", main_go_id()}});
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    ASSERT_GE(j["total_count"].get<int>(), 3) << j.dump(2);
    for (const auto& r : j["results"]) EXPECT_EQ(r["file_path"], "main.go");
}

TEST_F(SideEffectsFileIdTest, FileIdWithSameFilePathIsAccepted) {
    auto result = file_mode({{"file_id", main_go_id()}, {"file_path", "main.go"}});
    EXPECT_FALSE(result.is_error) << result.text;
}

TEST_F(SideEffectsFileIdTest, FileIdConflictingWithFilePathIsAnError) {
    auto result = file_mode({{"file_id", main_go_id()}, {"file_path", "other.go"}});
    ASSERT_TRUE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("main.go"), std::string::npos) << result.text;
}

TEST_F(SideEffectsFileIdTest, UnknownFileIdIsAnError) {
    auto result = file_mode({{"file_id", 999999}});
    ASSERT_TRUE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("999999"), std::string::npos) << result.text;
}

// =============================================================================
// Side effects handler tests
// =============================================================================

class SideEffectsTest : public ::testing::Test {
  protected:
    void SetUp() override {
        analyzer_ = std::make_unique<SideEffectAnalyzer>("go");

        // Create a pure function
        analyzer_->begin_function("pureFunc", "math.go", 1, 10);
        analyzer_->add_parameter("x", 0);
        analyzer_->record_access("x", {}, AccessType::Read, 2, 1);
        pure_info_ = analyzer_->end_function();

        // Create an impure function with global write
        analyzer_->begin_function("impureFunc", "state.go", 1, 15);
        analyzer_->record_access("globalVar", {}, AccessType::Write, 5, 1);
        impure_info_ = analyzer_->end_function();

        // Create a function with IO
        analyzer_->begin_function("ioFunc", "io.go", 1, 20);
        analyzer_->record_function_call("fmt.Println", "fmt", false, 5, 1);
        io_info_ = analyzer_->end_function();
    }

    std::unique_ptr<SideEffectAnalyzer> analyzer_;
    SideEffectInfo pure_info_;
    SideEffectInfo impure_info_;
    SideEffectInfo io_info_;
};

TEST_F(SideEffectsTest, DefaultModeIsSummary) {
    nlohmann::json params;
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    EXPECT_EQ(json["mode"].get<std::string>(), "summary");
    EXPECT_TRUE(json.contains("summary"));
}

TEST_F(SideEffectsTest, SummaryShowsCounts) {
    nlohmann::json params;
    params["mode"] = "summary";
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    auto& summary = json["summary"];
    EXPECT_GE(summary["total_functions"].get<int>(), 3);
}

TEST_F(SideEffectsTest, PureModeFiltersPure) {
    nlohmann::json params;
    params["mode"] = "pure";
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    EXPECT_EQ(json["mode"].get<std::string>(), "pure");
    for (const auto& r : json["results"]) {
        EXPECT_TRUE(r["is_pure"].get<bool>());
    }
}

TEST_F(SideEffectsTest, ImpureModeFiltersImpure) {
    nlohmann::json params;
    params["mode"] = "impure";
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    EXPECT_EQ(json["mode"].get<std::string>(), "impure");
    for (const auto& r : json["results"]) {
        EXPECT_FALSE(r["is_pure"].get<bool>());
    }
}

TEST_F(SideEffectsTest, FileModeRequiresPath) {
    nlohmann::json params;
    params["mode"] = "file";
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_TRUE(result.is_error);
}

TEST_F(SideEffectsTest, FileModeFilters) {
    nlohmann::json params;
    params["mode"] = "file";
    params["file_path"] = "math.go";
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    EXPECT_EQ(json["mode"].get<std::string>(), "file");
    for (const auto& r : json["results"]) {
        EXPECT_EQ(r["file_path"].get<std::string>(), "math.go");
    }
}

TEST_F(SideEffectsTest, CategoryModeRequiresCategory) {
    nlohmann::json params;
    params["mode"] = "category";
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_TRUE(result.is_error);
}

TEST_F(SideEffectsTest, UnknownModeReturnsError) {
    nlohmann::json params;
    params["mode"] = "nonexistent";
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_TRUE(result.is_error);
}

TEST_F(SideEffectsTest, SymbolModeRequiresName) {
    nlohmann::json params;
    params["mode"] = "symbol";
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_TRUE(result.is_error);
}

TEST_F(SideEffectsTest, IncludeReasonsFlag) {
    nlohmann::json params;
    params["mode"] = "impure";
    params["include_reasons"] = true;
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_FALSE(result.is_error);
}

TEST_F(SideEffectsTest, IncludeConfidenceFlag) {
    nlohmann::json params;
    params["mode"] = "pure";
    params["include_confidence"] = true;
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    for (const auto& r : json["results"]) {
        EXPECT_TRUE(r.contains("confidence"));
    }
}

// Fail loud (Karpathy #6): file mode on a path with no analyzed functions must
// carry a recovery hint, not a bare {results:[],total_count:0}.
TEST_F(SideEffectsTest, FileModeUnknownPathEmitsHint) {
    nlohmann::json params;
    params["mode"] = "file";
    params["file_path"] = "does_not_exist.go";
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    EXPECT_EQ(json["total_count"].get<int>(), 0);
    ASSERT_TRUE(json.contains("hint"));
    EXPECT_NE(json["hint"].get<std::string>().find("does_not_exist.go"),
              std::string::npos);
}

// A valid category with zero matches is a real empty — it still gets a hint so
// the caller knows to fall back to summary rather than assume "no data".
TEST_F(SideEffectsTest, CategoryNoMatchEmitsHint) {
    nlohmann::json params;
    params["mode"] = "category";
    params["category"] = "network";  // fixture has none
    auto result = handle_side_effects(params, *analyzer_, nullptr);
    EXPECT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    EXPECT_EQ(json["total_count"].get<int>(), 0);
    EXPECT_TRUE(json.contains("hint"));
}

// =============================================================================
// Code insight handler tests
// =============================================================================

class CodeInsightTest : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_code_insight_test_");
        std::filesystem::create_directories(temp_dir_);

        write_file(temp_dir_ / "main.go",
                   "package main\n\nfunc main() {\n\tprintln(\"hello\")\n}\n");
        write_file(temp_dir_ / "handler.go",
                   "package main\n\nfunc handleRequest() {}\n");

        Config config;
        config.project.root = temp_dir_.string();
        // The error-handling report is beta and ships dark; these fixtures
        // exercise analysis handlers, so flip the gate on.
        config.insight.error_report = "on";
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());
        engine_ = std::make_unique<CodebaseIntelligenceEngine>();
    }

    void TearDown() override {
        engine_.reset();
        indexer_.reset();
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    static void write_file(const std::filesystem::path& path,
                           const std::string& content) {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path);
        out << content;
    }

    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<CodebaseIntelligenceEngine> engine_;
};

// NOTE: handle_code_insight emits LCF text (not JSON). These tests assert LCF
// header + section presence; the mcp/code_insight integration goldens lock the
// full byte-level output.

TEST_F(CodeInsightTest, DefaultModeIsOverview) {
    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("LCF/1.0"), std::string::npos);
    EXPECT_NE(result.text.find("mode=overview"), std::string::npos);
    EXPECT_NE(result.text.find("== REPOSITORY MAP =="), std::string::npos);
    EXPECT_NE(result.text.find("== HEALTH =="), std::string::npos);
}

// side_effects symbol mode against a real index but an empty analyzer: the
// symbol resolves in the index, yet the analyzer holds no record for it. Must
// stay loud — a bare empty result reads as "pure" — via an explicit
// available=false + reason (not isError, which reads as a code failure), and
// the reason must name the file root-relative ("main.go", not the temp dir).
TEST_F(CodeInsightTest, SideEffectsSymbolFoundButNoRecordSaysWhy) {
    SideEffectAnalyzer empty_analyzer("go");
    nlohmann::json params;
    params["mode"] = "symbol";
    params["symbol_name"] = "main";
    auto result = handle_side_effects(params, empty_analyzer, indexer_.get());
    EXPECT_FALSE(result.is_error);
    auto na = nlohmann::json::parse(result.text);
    EXPECT_EQ(na.value("available", true), false);
    EXPECT_NE(na.value("reason", std::string()).find("no side-effect record"),
              std::string::npos);
    auto reason = na.value("reason", std::string());
    EXPECT_NE(reason.find("main"), std::string::npos);
    EXPECT_EQ(reason.find(temp_dir_.string()), std::string::npos)
        << "reason leaked absolute path: " << reason;
}

// side_effects symbol mode with a name the index does not hold: a lookup
// miss is a definitive negative answer, not a tool error.
TEST_F(CodeInsightTest, SideEffectsSymbolNotFoundIsNotAnError) {
    SideEffectAnalyzer analyzer("go");
    nlohmann::json params;
    params["mode"] = "symbol";
    params["symbol_name"] = "NoSuchSymbol99";
    auto result = handle_side_effects(params, analyzer, indexer_.get());
    EXPECT_FALSE(result.is_error);
    auto na = nlohmann::json::parse(result.text);
    EXPECT_EQ(na.value("available", true), false);
    EXPECT_NE(na.value("reason", std::string()).find("symbol not found"),
              std::string::npos);
}

// Same real index: symbol mode on a resolvable symbol emits a root-relative
// file_path (regression guard for the absolute-path leak that was fixed).
TEST_F(CodeInsightTest, SideEffectsSymbolEmitsRootRelativePath) {
    SideEffectAnalyzer analyzer("go");
    // Populate the analyzer from the real index so `main` has a record.
    analyzer.populate_from_index(*indexer_);
    nlohmann::json params;
    params["mode"] = "symbol";
    params["symbol_name"] = "main";
    auto result = handle_side_effects(params, analyzer, indexer_.get());
    ASSERT_FALSE(result.is_error) << result.text;
    auto json = nlohmann::json::parse(result.text);
    ASSERT_EQ(json["total_count"].get<int>(), 1);
    auto fp = json["results"][0]["file_path"].get<std::string>();
    EXPECT_EQ(fp, "main.go");
}

// Results are keyed file:line:column so two functions on the same line
// (or a method indented inside a class, at a non-zero start column) don't
// collide (a4431b9). A call site that still queries get_result with the
// default column 0 misses every symbol not starting at column 0.
class SideEffectsIndentedMethodTest : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_side_effects_indent_");
        std::filesystem::create_directories(temp_dir_);
        std::ofstream out(temp_dir_ / "svc.py");
        out << "class Service:\n"
               "    def touch_disk(self):\n"
               "        open('/tmp/x').read()\n";
        out.close();

        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        analyzer_ = std::make_unique<SideEffectAnalyzer>("generic");
        // Matches the real server wiring (runtime.cpp): the sink must be
        // set BEFORE index_directory so the AST pass's real-column results
        // land in the analyzer, then the heuristic pass augments them.
        indexer_->set_side_effect_sink(analyzer_.get());
        indexer_->index_directory(temp_dir_.string());
        analyzer_->populate_from_index(*indexer_);
    }

    void TearDown() override {
        analyzer_.reset();
        indexer_.reset();
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<SideEffectAnalyzer> analyzer_;
};

TEST_F(SideEffectsIndentedMethodTest, SymbolModeFindsMethodAtNonZeroColumn) {
    nlohmann::json params;
    params["mode"] = "symbol";
    params["symbol_name"] = "touch_disk";
    auto result = handle_side_effects(params, *analyzer_, indexer_.get());
    ASSERT_FALSE(result.is_error) << result.text;
    auto json = nlohmann::json::parse(result.text);
    ASSERT_EQ(json.value("available", true), true)
        << "reason: " << json.value("reason", std::string());
    ASSERT_EQ(json["total_count"].get<int>(), 1);
}

// S11 follow-up (criterion 3): with the extractor now passing the real start
// column to begin_function, two functions sharing one line (JS one-liner /
// minified style) must keep distinct results_ keys AND the error_handling
// index lookup must still find BOTH. The hand-built `file:line:0` key at
// error_handling_analyzer.cpp:125 predates the column fix: it looked up every
// function at column 0, so any function not seated at column 0 (i.e. both
// one-liners) was silently dropped from the scored set. error_handling reads
// through the analyzer's own (file,line,column) keying, so a mismatch is a
// miss — never a fallback.
TEST(SideEffectsSameLineColumnTest, JsFunctionsOnOneLineStayDistinctAndErrorHandlingFindsBoth) {
    auto dir = lci::test::unique_temp_dir("lci_side_effects_oneline_");
    std::filesystem::create_directories(dir);
    {
        std::ofstream out(dir / "one.js");
        out << "function alpha(){ open('/tmp/a'); return 1; } "
               "function beta(){ fetch('/x'); return 2; }\n";
    }
    Config config;
    config.project.root = dir.string();
    auto indexer = std::make_unique<MasterIndex>(config);
    auto analyzer = std::make_unique<SideEffectAnalyzer>("generic");
    indexer->set_side_effect_sink(analyzer.get());
    indexer->index_directory(dir.string());
    analyzer->populate_from_index(*indexer);
    analyzer->propagate_transitive(*indexer);

    // End-to-end through the extractor + index: the analyzer holds BOTH
    // functions under distinct keys.
    auto snap = indexer->ref_tracker().pin();
    int found_records = 0;
    for (const auto& name : {std::string_view("alpha"), std::string_view("beta")}) {
        auto hs = snap->find_symbols_by_name(name);
        ASSERT_FALSE(hs.empty()) << name << " missing from the index";
        const EnhancedSymbol* es = hs[0].get();
        auto info = analyzer->get_result(
            indexer->get_file_path(es->symbol.file_id), es->symbol.line,
            es->symbol.column);
        ASSERT_NE(info, nullptr)
            << name << " has no side-effect record at its (line,column)";
        EXPECT_EQ(info->function_name, name);
        ++found_records;
    }
    EXPECT_EQ(found_records, 2);

    // error_handling_analyzer must score BOTH, not drop them via the stale
    // column-0 key.
    auto eh = ErrorHandlingAnalyzer::analyze(*analyzer, *indexer,
                                             dir.string());
    EXPECT_EQ(eh.errors.functions_scored, 2)
        << "error_handling dropped a same-line function (stale :0 lookup)";

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// S11 follow-up (criterion 2): `SideEffectAnalyzer::fixpoint_truncated()` had
// no reader at all before this wiring, so a transitive assessment that hit the
// 100-iteration fixpoint cap was silently partial. The side_effects summary
// now carries a named truncation field. A 150-link chain g0->...->g149 needs
// more than kMaxPropagationIterations passes, so the MCP tool output — not just
// the analyzer's internal flag — must report it.
TEST(SideEffectsSummaryTruncationTest, LongChainSurfacesTruncationFieldInToolOutput) {
    constexpr int kChain = 150;
    auto dir = lci::test::unique_temp_dir("lci_se_trunc_tool_");
    std::filesystem::create_directories(dir);
    {
        std::ofstream o(dir / "chain.go");
        o << "package main\n\n";
        for (int i = 0; i < kChain; ++i) {
            if (i + 1 == kChain) {
                o << "func g" << i << "() {\n\tprintln(\"x\")\n}\n\n";
            } else {
                o << "func g" << i << "() {\n\tg" << (i + 1) << "()\n}\n\n";
            }
        }
    }
    Config config;
    config.project.root = dir.string();
    auto indexer = std::make_unique<MasterIndex>(config);
    auto analyzer = std::make_unique<SideEffectAnalyzer>("generic");
    indexer->index_directory(dir.string());
    analyzer->populate_from_index(*indexer);
    analyzer->propagate_transitive(*indexer);
    ASSERT_TRUE(analyzer->fixpoint_truncated())
        << "fixture does not actually exceed the fixpoint cap";

    nlohmann::json params;
    params["mode"] = "summary";
    auto result = handle_side_effects(params, *analyzer, indexer.get());
    ASSERT_FALSE(result.is_error) << result.text;
    auto json = nlohmann::json::parse(result.text);
    EXPECT_TRUE(json.value("fixpoint_truncated", false))
        << "truncation flag missing from side_effects summary output:\n"
        << result.text;

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// A stale column-0 key on ANY writer (populate_from_index, propagate_transitive
// or the three MCP query call sites) versus the real start column on the
// extractor's AST-pass key produces two disjoint entries for the SAME
// function: one carrying the precise AST-derived record, one a duplicate
// heuristic-only record shadowing it at column 0. Fixing every writer/reader
// to the real column collapses this back to exactly one record per function.
TEST_F(SideEffectsIndentedMethodTest, NoDuplicateRecordForIndentedMethod) {
    int matches = 0;
    for (const auto& [key, info] : analyzer_->results()) {
        if (info.function_name == "touch_disk") ++matches;
    }
    EXPECT_EQ(matches, 1) << "touch_disk has more than one SideEffectInfo "
                             "record -- a column-0 vs real-column key split";
}

TEST_F(CodeInsightTest, InvalidModeReturnsError) {
    nlohmann::json params;
    params["mode"] = "nonexistent_mode";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_TRUE(result.is_error);
}

// max_results was read as a raw int and cast to size_t at every cap site:
// -1 became SIZE_MAX (an unlimited dump, and clones' resize(SIZE_MAX) an
// internal error), 0 an empty report that looked like "nothing found".
TEST_F(CodeInsightTest, OutOfRangeMaxResultsIsRejected) {
    const std::vector<nlohmann::json> bad = {-1, 0, 10001, 2.5, "10"};
    const std::vector<std::pair<std::string, std::string>> modes = {
        {"overview", ""},
        {"detailed", "clones"},
        {"detailed", "deadcode"},
        {"detailed", "modules"},
    };
    for (const auto& [mode, analysis] : modes) {
        for (const auto& v : bad) {
            nlohmann::json params;
            params["mode"] = mode;
            if (!analysis.empty()) params["analysis"] = analysis;
            params["max_results"] = v;
            auto result = handle_code_insight(params, *engine_, *indexer_);
            EXPECT_TRUE(result.is_error) << mode << "/" << analysis << " "
                                         << v.dump() << "\n" << result.text;
            EXPECT_NE(result.text.find("max_results must be an integer"),
                      std::string::npos)
                << mode << "/" << analysis << " " << v.dump() << "\n"
                << result.text;
        }
        nlohmann::json ok;
        ok["mode"] = mode;
        if (!analysis.empty()) ok["analysis"] = analysis;
        ok["max_results"] = 5;
        auto result = handle_code_insight(ok, *engine_, *indexer_);
        EXPECT_FALSE(result.is_error) << mode << "/" << analysis << "\n"
                                      << result.text;
    }
}

// The index keeps its files in a hash map, so the walk order differed from one
// process to the next and MODULES and CLUSTERS differed with it.
TEST_F(CodeInsightTest, CorpusIsGatheredInPathOrder) {
    for (int i = 0; i < 32; ++i) {
        const std::string n = std::to_string(i);
        write_file(temp_dir_ / ("pkg" + n) / ("f" + n + ".go"),
                   "package pkg\n\nfunc F" + n + "() {}\n");
    }
    Config config;
    config.project.root = temp_dir_.string();
    MasterIndex indexer(config);
    indexer.index_directory(temp_dir_.string());

    insight::AttributeScope scope;
    std::string error;
    ASSERT_TRUE(insight::parse_attribute_scope(
        nlohmann::json::object(), indexer.attr_registry(), scope, error));
    const auto corpus = insight::gather_file_symbol_data(indexer, scope);
    std::vector<std::string> paths;
    for (const auto& f : corpus.analyzed) paths.push_back(f.path);
    ASSERT_EQ(paths.size(), 34u);
    EXPECT_TRUE(std::is_sorted(paths.begin(), paths.end()));
}

// max_results reached only some of the lists; the others printed their own
// fixed length whatever the caller asked for.
TEST_F(CodeInsightTest, MaxResultsCapsStructureTopDirs) {
    write_file(temp_dir_ / "alpha" / "a.go", "package alpha\n\nfunc A() {}\n");
    write_file(temp_dir_ / "beta" / "b.go", "package beta\n\nfunc B() {}\n");
    indexer_->index_directory(temp_dir_.string());

    auto top_dir_rows = [](const std::string& text) {
        const auto at = text.find("top_dirs:\n");
        EXPECT_NE(at, std::string::npos) << text;
        int rows = 0;
        std::istringstream in(text.substr(at + 10));
        for (std::string line; std::getline(in, line);) {
            if (line.rfind("  ", 0) != 0) break;
            ++rows;
        }
        return rows;
    };
    nlohmann::json params;
    params["mode"] = "structure";
    auto all = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_FALSE(all.is_error) << all.text;
    EXPECT_EQ(top_dir_rows(all.text), 3) << all.text;  // ".", alpha, beta

    params["max_results"] = 1;
    auto one = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_FALSE(one.is_error) << one.text;
    EXPECT_EQ(top_dir_rows(one.text), 1) << one.text;
}

TEST_F(CodeInsightTest, MaxResultsCapsOverviewEntryPoints) {
    write_file(temp_dir_ / "api.go",
               "package main\n\nfunc FirstExport() {}\n"
               "func SecondExport() {}\nfunc ThirdExport() {}\n");
    indexer_->index_directory(temp_dir_.string());

    auto api_rows = [](const std::string& text) {
        int rows = 0;
        for (auto at = text.find("  api: "); at != std::string::npos;
             at = text.find("  api: ", at + 1))
            ++rows;
        return rows;
    };
    nlohmann::json params;
    auto all = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_EQ(api_rows(all.text), 3) << all.text;

    params["max_results"] = 1;
    auto one = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_EQ(api_rows(one.text), 1) << one.text;
    EXPECT_NE(one.text.find("... and 2 more exported"), std::string::npos)
        << one.text;
}

TEST_F(CodeInsightTest, GitModesRefuseValuesTheyCannotHonour) {
    nlohmann::json hotspots = {{"mode", "git_hotspots"}, {"time_window", "2w"}};
    auto window = handle_code_insight(hotspots, *engine_, *indexer_);
    EXPECT_TRUE(window.is_error) << window.text;
    EXPECT_NE(window.text.find("invalid time_window '2w'"), std::string::npos)
        << window.text;

    nlohmann::json staged = {{"mode", "git_analyze"}, {"base_ref", "main"}};
    auto refs = handle_code_insight(staged, *engine_, *indexer_);
    EXPECT_TRUE(refs.is_error) << refs.text;
    EXPECT_NE(refs.text.find("takes no base_ref"), std::string::npos)
        << refs.text;
}

TEST_F(CodeInsightTest, OverviewModeProducesResponse) {
    nlohmann::json params;
    params["mode"] = "overview";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("mode=overview"), std::string::npos);
    EXPECT_NE(result.text.find("tier=1"), std::string::npos);
}

TEST_F(CodeInsightTest, StatisticsModeWorks) {
    nlohmann::json params;
    params["mode"] = "statistics";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("mode=statistics"), std::string::npos);
    EXPECT_NE(result.text.find("== STATISTICS =="), std::string::npos);
}

TEST_F(CodeInsightTest, StructureModeWorks) {
    nlohmann::json params;
    params["mode"] = "structure";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("mode=structure"), std::string::npos);
    EXPECT_NE(result.text.find("== STRUCTURE =="), std::string::npos);
}

// fallow-class circular dependency detection: mutual package IMPORTS couple
// whole packages even when no call edge closes a loop — the call-graph CYCLES
// section cannot see them.
TEST(CodeInsightImportCycles, ReportsMutualPackageImports) {
    auto dir = lci::test::unique_temp_dir("lci_import_cycles_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir / "alpha");
    std::filesystem::create_directories(dir / "beta");
    {
        std::ofstream f(dir / "go.mod");
        f << "module example.com/app\n";
    }
    {
        std::ofstream f(dir / "alpha" / "a.go");
        f << "package alpha\n\nimport \"example.com/app/beta\"\n\n"
             "func A() { beta.B() }\n";
    }
    {
        std::ofstream f(dir / "beta" / "b.go");
        f << "package beta\n\nimport \"example.com/app/alpha\"\n\n"
             "func B() {}\nfunc C() { alpha.A() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    params["mode"] = "unified";
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("import_cycles=1"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("alpha <-> beta"), std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

// Dead-code is an @lci:-annotation-curated flow (2026-08-31): static
// reachability surfaces candidates; annotations resolve the ambiguous ones
// (dynamic dispatch, function values, public API), and flow=true drives an
// agent through what needs marking.
TEST(CodeInsightDeadCode, UnusedTypesSurfaced) {
    auto dir = lci::test::unique_temp_dir("lci_deadcode_types_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "lib.hpp");
        f << "#pragma once\n"
             "struct UsedThing { int x; };\n"
             "struct GhostThing { int y; };\n"
             "UsedThing make();\n";
    }
    {
        std::ofstream f(dir / "lib.cpp");
        f << "#include \"lib.hpp\"\n"
             "UsedThing make() { UsedThing t; return t; }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "deadcode";
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("== UNUSED TYPES =="), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("GhostThing"), std::string::npos)
        << result.text;
    EXPECT_EQ(result.text.find("struct UsedThing "), std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

// @lci:exclude[deadcode] and used-labels suppress a candidate; the flow view
// lists what still needs a decision.
TEST(CodeInsightDeadCode, AnnotationSuppressesAndFlowLists) {
    auto dir = lci::test::unique_temp_dir("lci_deadcode_annot_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "main.go");
        f << "package main\n\n"
             "func main() { register() }\n"
             "func register() {}\n"
             "// @lci:exclude[deadcode]\n"
             "func handler() {}\n"   // annotated used -> suppressed
             "func rawHandler() {}\n";  // truly unreferenced -> candidate
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;
    auto annotator = std::make_unique<SemanticAnnotator>();
    annotator->populate_from_index(indexer);

    // Plain view with the annotator: handler suppressed, rawHandler listed.
    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "deadcode";
    auto plain = handle_code_insight(params, engine, indexer, nullptr,
                                     nullptr, annotator.get());
    ASSERT_FALSE(plain.is_error) << plain.text;
    EXPECT_NE(plain.text.find("== UNUSED PRIVATE =="), std::string::npos)
        << plain.text;
    EXPECT_NE(plain.text.find("rawHandler"), std::string::npos) << plain.text;
    EXPECT_EQ(plain.text.find("handler ("), std::string::npos)
        << "annotated handler must be suppressed: " << plain.text;

    // Flow view: worklist naming the pending candidate and the markers.
    params["flow"] = true;
    auto flow = handle_code_insight(params, engine, indexer, nullptr, nullptr,
                                    annotator.get());
    ASSERT_FALSE(flow.is_error) << flow.text;
    EXPECT_NE(flow.text.find("== ANNOTATION FLOW =="), std::string::npos)
        << flow.text;
    EXPECT_NE(flow.text.find("rawHandler"), std::string::npos) << flow.text;
    EXPECT_NE(flow.text.find("@lci:exclude[deadcode]"), std::string::npos)
        << flow.text;
    EXPECT_NE(flow.text.find("@lci:labels[dead]"), std::string::npos)
        << flow.text;
    // The annotated one is not pending.
    EXPECT_EQ(flow.text.find("UNUSED PRIVATE handler ("), std::string::npos)
        << flow.text;

    std::filesystem::remove_all(dir);
}

// @lci:labels[dead] confirms a symbol that would otherwise look referenced:
// a confirmed-dead symbol is always listed.
TEST(CodeInsightDeadCode, LabelDeadConfirms) {
    auto dir = lci::test::unique_temp_dir("lci_deadcode_confirm_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "lib.hpp");
        f << "#pragma once\n"
             "// @lci:labels[dead]\n"
             "struct Doomed { int x; };\n"
             "Doomed useDoomed();\n";  // Doomed IS referenced, but marked dead
    }
    {
        std::ofstream f(dir / "lib.cpp");
        f << "#include \"lib.hpp\"\n"
             "Doomed useDoomed() { Doomed d; return d; }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;
    auto annotator = std::make_unique<SemanticAnnotator>();
    annotator->populate_from_index(indexer);

    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "deadcode";
    auto result = handle_code_insight(params, engine, indexer, nullptr,
                                      nullptr, annotator.get());
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("Doomed"), std::string::npos)
        << "label[dead] must force-list even a referenced symbol: "
        << result.text;

    std::filesystem::remove_all(dir);
}

// The annotation path driver (analysis=annotate) walks an agent through
// every @lci: annotation LCI supports: entry points, community domains,
// hot-path/loop memory hints, and dead code. Each dimension lists the
// elements that would benefit and the exact marker to add.
TEST(CodeInsightAnnotate, DrivesAllDimensions) {
    auto dir = lci::test::unique_temp_dir("lci_annotate_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        // A small call graph: Serve (exported entry-ish) -> handle -> work;
        // a recursive walk; a dead helper.
        std::ofstream f(dir / "srv.go");
        f << "package srv\n\n"
             "func Serve() { handle() }\n"
             "func handle() { work(); walk(3) }\n"
             "func work() {}\n"
             "func walk(n int) { if n > 0 { walk(n-1) } }\n"
             "func deadHelper() {}\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;
    auto annotator = std::make_unique<SemanticAnnotator>();
    annotator->populate_from_index(indexer);

    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "annotate";
    auto result = handle_code_insight(params, engine, indexer, nullptr,
                                      nullptr, annotator.get());
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("== ANNOTATION PATH =="), std::string::npos)
        << result.text;
    // Every dimension's marker vocabulary is documented.
    EXPECT_NE(result.text.find("@lci:labels[entry]"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("@lci:call-frequency[hot-path]"),
              std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("@lci:loop-bounded"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("@lci:exclude[deadcode]"), std::string::npos)
        << result.text;
    // walk is recursive -> a loop-bound candidate.
    EXPECT_NE(result.text.find("walk"), std::string::npos) << result.text;

    std::filesystem::remove_all(dir);
}

// A target filter narrows the driver to one dimension.
TEST(CodeInsightAnnotate, TargetFilterSelectsDimension) {
    auto dir = lci::test::unique_temp_dir("lci_annotate_target_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "srv.go");
        f << "package srv\n\n"
             "func Serve() { handle() }\n"
             "func handle() { work() }\n"
             "func work() {}\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;
    auto annotator = std::make_unique<SemanticAnnotator>();
    annotator->populate_from_index(indexer);

    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "annotate";
    params["target"] = "entry";
    auto result = handle_code_insight(params, engine, indexer, nullptr,
                                      nullptr, annotator.get());
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("-- ENTRY"), std::string::npos) << result.text;
    // Other dimensions' section headers are absent under a target filter.
    EXPECT_EQ(result.text.find("-- DEADCODE"), std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

// An @lci annotation removes an element from its dimension's worklist.
TEST(CodeInsightAnnotate, AnnotatedElementLeavesWorklist) {
    auto dir = lci::test::unique_temp_dir("lci_annotate_supp_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "srv.go");
        f << "package srv\n\n"
             "// @lci:labels[entry]\n"
             "func Serve() { handle() }\n"
             "func handle() {}\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;
    auto annotator = std::make_unique<SemanticAnnotator>();
    annotator->populate_from_index(indexer);

    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "annotate";
    params["target"] = "entry";
    auto result = handle_code_insight(params, engine, indexer, nullptr,
                                      nullptr, annotator.get());
    ASSERT_FALSE(result.is_error) << result.text;
    // Serve is already labeled entry -> not pending under the entry target.
    EXPECT_EQ(result.text.find("Serve ("), std::string::npos) << result.text;

    std::filesystem::remove_all(dir);
}

// Dead-code candidates whose name is dynamically dispatched are MARKED (not
// suppressed — the by-name count is a lower bound): the flow hands the agent
// the exact tag (@lci:labels[dynamic]) to resolve the ambiguity.
TEST(CodeInsightDeadCode, MarksDynamicallyDispatchedCandidates) {
    auto dir = lci::test::unique_temp_dir("lci_dc_dyn_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "srv.go");
        f << "package srv\n\n"
             "type impl struct{}\n"
             "func (i *impl) serve() {}\n"   // unexported, 0 static callers
             "func run(xs []interface{ serve() }) {\n"
             "    for _, x := range xs { x.serve() }\n"  // dynamic dispatch
             "}\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "deadcode";
    params["flow"] = true;
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    // serve is a candidate whose name is dynamically dispatched -> the flow
    // carries the dynamic evidence and the resolving tag.
    if (result.text.find("serve") != std::string::npos) {
        EXPECT_NE(result.text.find("dynamically dispatched"),
                  std::string::npos)
            << result.text;
        EXPECT_NE(result.text.find("@lci:labels[dynamic]"),
                  std::string::npos)
            << result.text;
    }

    std::filesystem::remove_all(dir);
}

// The DYNAMIC section maps where the code opts OUT of static analysis:
// dynamic-dispatch call sites (through unknown receivers), the hubs that make
// them, and symbols reachable only dynamically. Using dynamic features
// explicitly limits what static analysis can see — that map is the value.
TEST(CodeInsightDynamic, ReportsDynamicDispatch) {
    auto dir = lci::test::unique_temp_dir("lci_dynamic_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        // handler dispatches through an interface value (dynamic); target is
        // reachable only through that dynamic call.
        std::ofstream f(dir / "srv.go");
        f << "package srv\n\n"
             "type Handler interface { Serve() }\n"
             "func run(h Handler) { h.Serve() }\n"
             "type Impl struct{}\n"
             "func (i *Impl) Serve() {}\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    params["mode"] = "unified";
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("== DYNAMIC =="), std::string::npos)
        << result.text;
    // h.Serve() is a dynamic-dispatch call site.
    EXPECT_NE(result.text.find("dynamic_call_sites="), std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

// ANA-8, direction 1: an unresolved member CALL (`.size()`, `.empty()` on a
// receiver whose static type the index cannot see) is NOT dynamic dispatch.
// The receiver's type being unknown says nothing about runtime dispatch — the
// target is simply outside the index. Reporting it as DYNAMIC inflates the
// "control flow hidden from static analysis" map with ordinary stdlib calls
// (on this repo's self-probe `size` alone was the top "reached only
// dynamically" symbol with 1636 callers). With no genuine dynamic call site in
// the corpus the section must not appear at all (it is gated on dynamic>0).
TEST(CodeInsightDynamic, UnresolvedMemberCallsAreNotDynamic) {
    auto dir = lci::test::unique_temp_dir("lci_dynamic_unres_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "lib.cpp");
        f << "#include <vector>\n"
             "struct Widget { int compute() { return 0; } };\n"
             "int use(std::vector<int>& v) { return v.size() + v.empty(); }\n"
             "int f(Widget& w) { return w.compute(); }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    auto result = handle_code_insight({{"mode", "unified"}}, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    // No interface/virtual/reflection evidence -> no DYNAMIC section, and the
    // member calls are not named as dispatch hubs.
    EXPECT_EQ(result.text.find("== DYNAMIC =="), std::string::npos)
        << "unresolved member calls were reported as dynamic dispatch:\n"
        << result.text;
    EXPECT_EQ(result.text.find("dynamic_calls=2"), std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

// ANA-8, direction 2 + the "both directions" pin: a call through a real
// interface method stays DYNAMIC while an ordinary unresolved member call in
// the same corpus does not. The fixture holds three interface dispatches
// (h.Serve() through a typed param, c.h.Serve() through a field, x.Serve()
// through a slice of interface values) and four unresolved member calls
// (vector::size/empty, Widget::compute, set::size through a field); the count
// must be 3, not 7.
TEST(CodeInsightDynamic, InterfaceMethodStaysDynamicWhileMemberCallsDoNot) {
    auto dir = lci::test::unique_temp_dir("lci_dynamic_iface_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "mix.go");
        f << "package mix\n\n"
             "type Handler interface { Serve() }\n"
             "func run(h Handler) { h.Serve() }\n"
             "type C struct{ h Handler }\n"
             "func (c C) m() { c.h.Serve() }\n"
             "var xs []Handler\n"
             "func loop() { for _, x := range xs { x.Serve() } }\n"
             "type Impl struct{}\n"
             "func (i *Impl) Serve() {}\n"
             "type Tracker struct{ files ExternalSet }\n"
             "func (t Tracker) size() int { return t.files.size() }\n";
    }
    {
        std::ofstream f(dir / "lib.cpp");
        f << "#include <vector>\n"
             "struct Widget { int compute() { return 0; } };\n"
             "int use(std::vector<int>& v) { return v.size() + v.empty(); }\n"
             "int f(Widget& w) { return w.compute(); }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    auto result = handle_code_insight({{"mode", "unified"}}, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    ASSERT_NE(result.text.find("== DYNAMIC =="), std::string::npos)
        << result.text;
    // The three interface calls are named as such (Serve is declaration-only).
    EXPECT_NE(result.text.find("dynamic_call_sites=3 of 7 calls"),
              std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("Serve"), result.text.find("== DYNAMIC =="))
        << result.text;
    // The unresolved member calls are not dynamic: no hub makes 2 of them and
    // no member name is listed as "reached only dynamically".
    EXPECT_EQ(result.text.find("dynamic_calls=2"), std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

TEST_F(CodeInsightTest, DetailedModeWorks) {
    // detailed with default analysis (modules) now actually dispatches to
    // ModuleAnalyzer (was a silent overview fallback before).
    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "modules";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("mode=detailed"), std::string::npos);
    EXPECT_NE(result.text.find("sub=modules"), std::string::npos);
    EXPECT_NE(result.text.find("== MODULES =="), std::string::npos);
}

TEST_F(CodeInsightTest, DetailedLayersDispatches) {
    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "layers";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("sub=layers"), std::string::npos);
    EXPECT_NE(result.text.find("== LAYERS =="), std::string::npos);
}

TEST_F(CodeInsightTest, DetailedFeaturesDispatches) {
    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "features";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("sub=features"), std::string::npos);
    EXPECT_NE(result.text.find("== FEATURES =="), std::string::npos);
}

TEST_F(CodeInsightTest, DetailedTermsDispatches) {
    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "terms";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("sub=terms"), std::string::npos);
    EXPECT_NE(result.text.find("== TERMS =="), std::string::npos);
}

TEST_F(CodeInsightTest, DetailedInvalidSubReturnsError) {
    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "bogus";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_TRUE(result.is_error);
}

TEST_F(CodeInsightTest, UnifiedModeWorks) {
    nlohmann::json params;
    params["mode"] = "unified";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("mode=unified"), std::string::npos);
    EXPECT_NE(result.text.find("== REPOSITORY MAP =="), std::string::npos);
    EXPECT_NE(result.text.find("== HEALTH =="), std::string::npos);
    EXPECT_NE(result.text.find("== MODULES =="), std::string::npos);
    EXPECT_NE(result.text.find("== STATISTICS =="), std::string::npos);
}

// The LCF header's tokens= was once a pre-computed estimate made BEFORE the
// body existed (or a hardcoded 20/100) — a multi-section unified
// output claimed tokens=~370 regardless of content. The header must state
// the real token estimate of the emitted body (chars/4, the convention
// hydrate_reference uses) within 10%.
TEST_F(CodeInsightTest, LcfHeaderTokensMatchEmittedBody) {
    for (const char* mode : {"unified", "overview", "structure",
                             "statistics"}) {
        nlohmann::json params;
        params["mode"] = mode;
        auto result = handle_code_insight(params, *engine_, *indexer_);
        ASSERT_FALSE(result.is_error) << mode << ": " << result.text;

        const std::string& text = result.text;
        auto hdr_end = text.find("\n---\n");
        ASSERT_NE(hdr_end, std::string::npos) << mode << ": no header";
        auto tok = text.find("\ntokens=");
        ASSERT_NE(tok, std::string::npos) << mode;
        ASSERT_LT(tok, hdr_end) << mode << ": tokens= not in the header";
        int claimed = std::stoi(text.substr(tok + 8));
        size_t body_chars = text.size() - (hdr_end + 5);
        int real = static_cast<int>(body_chars / 4);
        double lo = real * 0.9, hi = real * 1.1 + 1;
        EXPECT_GE(claimed, static_cast<int>(lo))
            << mode << ": claimed=" << claimed << " real=" << real;
        EXPECT_LE(claimed, static_cast<int>(hi))
            << mode << ": claimed=" << claimed << " real=" << real;
    }
}

// D1 enforcement: attribute-tagged files (test/example/vendored/...) are
// excluded from EVERY code_insight analysis section — entry points, health,
// load-bearing, modules, vocabulary — and the exclusion is labeled in
// == SUMMARY ==, never silent. structure mode counts the same classifier's
// buckets. Fixture mirrors the verified defects: chi's _examples main.go
// entry points, guzzle's *Test.php production classification.
class CodeInsightAttrTest : public CodeInsightTest {
  protected:
    void SetUp() override {
        CodeInsightTest::SetUp();
        write_file(temp_dir_ / "_examples" / "demo" / "main.go",
                   "package main\n\nfunc main() {}\n\n"
                   "func ExampleWidget() {}\n");
        write_file(temp_dir_ / "tests" / "HandlerTest.php",
                   "<?php\nclass HandlerTest {\n"
                   "  public function testSend() {}\n}\n");
        indexer_->index_directory(temp_dir_.string());
    }
};

TEST_F(CodeInsightAttrTest, UnifiedExcludesTaggedFilesAndLabelsIt) {
    nlohmann::json params;
    params["mode"] = "unified";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_FALSE(result.is_error);
    // No example/test symbols in any section.
    EXPECT_EQ(result.text.find("ExampleWidget"), std::string::npos)
        << result.text;
    EXPECT_EQ(result.text.find("HandlerTest"), std::string::npos);
    EXPECT_EQ(result.text.find("testSend"), std::string::npos);
    // Production entry point still present.
    EXPECT_NE(result.text.find("main.go"), std::string::npos);
    // The exclusion is labeled with its attribute AND the directory the files
    // came from — a bare count says something was left out but not what.
    EXPECT_NE(result.text.find("excluded_from_analysis:"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("test=1 (tests/)"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("example=1 (_examples/)"), std::string::npos)
        << result.text;
}

// The attributes parameter: the default covers shipping code, and a caller can
// ask for the excluded trees explicitly instead of being told a number they
// cannot re-aim. The header always says which set the numbers cover.
TEST_F(CodeInsightAttrTest, DefaultIsShippingAndIsStatedInTheHeader) {
    nlohmann::json params;
    params["mode"] = "unified";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("attributes=shipping"), std::string::npos)
        << result.text;
}

TEST_F(CodeInsightAttrTest, AttributesAllAnalyzesTheExcludedTreesToo) {
    nlohmann::json params;
    params["mode"] = "unified";
    params["attributes"] = "all";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("attributes=all"), std::string::npos) << result.text;
    // Nothing is excluded any more, so the exclusion block is gone.
    EXPECT_EQ(result.text.find("excluded_from_analysis:"), std::string::npos)
        << result.text;
}

TEST_F(CodeInsightAttrTest, AttributesTakesAListOfNames) {
    nlohmann::json params;
    params["mode"] = "unified";
    params["attributes"] = nlohmann::json::array({"test", "example"});
    auto result = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("attributes=test,example"), std::string::npos)
        << result.text;
    // Production is now the excluded set.
    EXPECT_NE(result.text.find("production="), std::string::npos)
        << result.text;
}

// An attribute name this project does not have is an error, not a silent
// empty analysis: analyzing a different set than the caller asked for is the
// worse failure.
TEST_F(CodeInsightAttrTest, UnknownAttributeNameIsAnError) {
    nlohmann::json params;
    params["mode"] = "unified";
    params["attributes"] = "benchmarks";  // the attribute is "benchmark"
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_TRUE(result.is_error);
    EXPECT_NE(result.text.find("benchmarks"), std::string::npos) << result.text;
    EXPECT_NE(result.text.find("benchmark"), std::string::npos) << result.text;
}

TEST_F(CodeInsightAttrTest, StructureCountsViaClassifier) {
    nlohmann::json params;
    params["mode"] = "structure";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_FALSE(result.is_error);
    // tests= counts the classifier's Test files (the PHP *Test.php that the
    // old extension-only categorizer scored as tests=0 on guzzle);
    // example= surfaces the tagged _examples file.
    EXPECT_NE(result.text.find("tests=1"), std::string::npos) << result.text;
    EXPECT_NE(result.text.find("example=1"), std::string::npos);
}

// The base fixture's temp_dir_ is not a git repo. A well-formed request whose
// environmental precondition is absent is NOT a tool error (isError would read
// as a code failure to agent callers): both git modes return a successful,
// self-describing not-applicable block — explicit available=false + reason,
// never a fake zero-STATISTICS block.
TEST_F(CodeInsightTest, GitAnalyzeReportsUnavailableOnNonGitDir) {
    nlohmann::json params;
    params["mode"] = "git_analyze";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("available=false"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("not a git repository"), std::string::npos);
    // No fabricated analysis data alongside the not-applicable marker.
    EXPECT_EQ(result.text.find("files_changed"), std::string::npos);
}

TEST_F(CodeInsightTest, GitHotspotsReportsUnavailableOnNonGitDir) {
    nlohmann::json params;
    params["mode"] = "git_hotspots";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("available=false"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("not a git repository"), std::string::npos);
    EXPECT_EQ(result.text.find("files_analyzed"), std::string::npos);
}

// Real-repo fixture: git-init a throwaway repo with several commits so both git
// modes have history to analyze. Asserts the real LCF sections appear (no mocks,
// real git::Analyzer + git::FrequencyAnalyzer).
class CodeInsightGitTest : public ::testing::Test {
  protected:
    void SetUp() override {
        repo_ = lci::test::unique_temp_dir("lci_ci_git_repo_");
        std::filesystem::remove_all(repo_);
        std::filesystem::create_directories(repo_);
        ASSERT_TRUE(git("init"));
        git("config user.email t@t.com");
        git("config user.name t");

        // Three commits touching churn.go so it becomes a hotspot.
        for (int rev = 0; rev < 3; ++rev) {
            std::ofstream f(repo_ / "churn.go");
            f << "package main\n\nfunc Churn() int { return " << rev << "; }\n";
            f.close();
            ASSERT_TRUE(git("add ."));
            ASSERT_TRUE(git("commit -m rev" + std::to_string(rev)));
        }

        // A staged long function (>100 lines) so git_analyze (default scope=
        // staged) surfaces a metrics finding deterministically.
        {
            std::ofstream f(repo_ / "huge.go");
            f << "package main\n\nfunc Huge() int {\n\tx := 0\n";
            for (int i = 0; i < 130; ++i) f << "\tx += " << i << "\n";
            f << "\treturn x\n}\n";
        }
        ASSERT_TRUE(git("add huge.go"));

        Config config;
        config.project.root = repo_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(repo_.string());
        engine_ = std::make_unique<CodebaseIntelligenceEngine>();
    }

    void TearDown() override {
        engine_.reset();
        indexer_.reset();
        std::error_code ec;
        std::filesystem::remove_all(repo_, ec);
    }

    bool git(const std::string& args) { return test::run_git(repo_, args); }

    std::filesystem::path repo_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<CodebaseIntelligenceEngine> engine_;
};

TEST_F(CodeInsightGitTest, GitAnalyzeSurfacesRealChanges) {
    nlohmann::json params;
    params["mode"] = "git_analyze";
    params["scope"] = "staged";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("mode=git_analyze"), std::string::npos);
    EXPECT_NE(result.text.find("== GIT CHANGES =="), std::string::npos);
    // The staged long function must surface as a metrics issue.
    EXPECT_NE(result.text.find("metrics_issues:"), std::string::npos);
    EXPECT_NE(result.text.find("Huge"), std::string::npos);
}

// A misspelt scope ("wpi") silently analysed the staged set and reported it
// as the answer; analysis=impact already refuses an unknown scope.
TEST_F(CodeInsightGitTest, GitAnalyzeRefusesAnUnknownScope) {
    nlohmann::json params;
    params["mode"] = "git_analyze";
    params["scope"] = "wpi";
    auto result = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_TRUE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("wpi"), std::string::npos) << result.text;
}

TEST_F(CodeInsightGitTest, GitHotspotsSurfacesRealChurn) {
    nlohmann::json params;
    params["mode"] = "git_hotspots";
    params["time_window"] = "1y";  // wide window so the 3 commits are in range
    auto result = handle_code_insight(params, *engine_, *indexer_);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("mode=git_hotspots"), std::string::npos);
    EXPECT_NE(result.text.find("== GIT HOTSPOTS =="), std::string::npos);
    EXPECT_NE(result.text.find("window=1y"), std::string::npos);
}

// Load-bearing centrality: a leaf called transitively by the whole chain must
// outrank its callers. Real call graph, weight-1.0 reachability, no mocks.
TEST(CodeInsightLoadBearing, RanksByTransitiveReach) {
    auto dir = lci::test::unique_temp_dir("lci_loadbearing_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "chain.go");
        f << "package main\n\n"
             "func leaf() int { return 1 }\n"
             "func mid() int { return leaf() }\n"
             "func top() int { return mid() }\n"
             "func main() { _ = top() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;  // default overview
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    ASSERT_NE(result.text.find("== LOAD BEARING =="), std::string::npos)
        << result.text;

    // `leaf` is reachable from mid, top, main → must rank above `top`
    // (reachable only from main). First listed = highest reach.
    auto lb = result.text.find("== LOAD BEARING ==");
    auto leaf_pos = result.text.find("leaf", lb);
    auto top_pos = result.text.find("top (", lb);
    ASSERT_NE(leaf_pos, std::string::npos);
    EXPECT_TRUE(top_pos == std::string::npos || leaf_pos < top_pos)
        << "leaf must outrank top in load-bearing order\n" << result.text;

    std::filesystem::remove_all(dir);
}

// What is annotated already takes no place in the list: with max_results 1 the
// next one is named, not "none pending".
TEST_F(CodeInsightTest, AnnotateListsTheNextOneAfterAnAnnotatedOne) {
    write_file(temp_dir_ / "hot.go",
               "package main\n\n"
               "// @lci:call-frequency[hot-path]\n"
               "func deepest() {\n\tprintln(1)\n\tprintln(2)\n}\n\n"
               "func middle() {\n\tdeepest()\n\tprintln(3)\n}\n\n"
               "func upper() {\n\tmiddle()\n\tprintln(4)\n}\n");
    indexer_->index_directory(temp_dir_.string());
    SemanticAnnotator annotator;
    annotator.populate_from_index(*indexer_);
    nlohmann::json params{{"mode", "detailed"},
                          {"analysis", "annotate"},
                          {"target", "hotpath"},
                          {"max_results", 1}};
    const auto result = handle_code_insight(params, *engine_, *indexer_,
                                            nullptr, nullptr, &annotator);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_EQ(result.text.find("  deepest ("), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("  middle ("), std::string::npos)
        << result.text;
}

// Real graph clustering + cycle detection surfaced in the overview. Two
// mutually-recursive groups (each a cycle) wired into one file; overview must
// emit == CLUSTERS == (Louvain) and == CYCLES == (SCC).
TEST(CodeInsightGraphSignals, SurfacesClustersAndCycles) {
    auto dir = lci::test::unique_temp_dir("lci_graphsignals_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "g.go");
        // Group A: a1<->a2 (cycle). Group B: b1<->b2 (cycle). a2 bridges to b1.
        f << "package main\n\n"
             "func a1() int { return a2() }\n"
             "func a2() int { return a1() + b1() }\n"
             "func b1() int { return b2() }\n"
             "func b2() int { return b1() }\n"
             "func main() { _ = a1() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;  // overview
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("== CLUSTERS =="), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("modularity="), std::string::npos);
    EXPECT_NE(result.text.find("== CYCLES =="), std::string::npos)
        << result.text;
    // The bridge between the two groups is a betweenness broker.
    EXPECT_NE(result.text.find("brokers:"), std::string::npos) << result.text;

    std::filesystem::remove_all(dir);
}

// max_results shortens the list, never the count.
TEST_F(CodeInsightTest, CycleCountDoesNotDependOnMaxResults) {
    write_file(temp_dir_ / "loops.go",
               "package main\n\n"
               "func a1() { a2() }\nfunc a2() { a1() }\n"
               "func b1() { b2() }\nfunc b2() { b1() }\n"
               "func c1() { c2() }\nfunc c2() { c1() }\n");
    indexer_->index_directory(temp_dir_.string());
    nlohmann::json params;
    params["max_results"] = 1;
    const auto result = handle_code_insight(params, *engine_, *indexer_);
    const auto at = result.text.find("== CYCLES ==\n");
    ASSERT_NE(at, std::string::npos) << result.text;
    const std::string cycles =
        result.text.substr(at, result.text.find("---", at) - at);
    EXPECT_NE(cycles.find("count=3\n"), std::string::npos) << cycles;
    EXPECT_NE(cycles.find("... and 2 more\n"), std::string::npos) << cycles;
}

// Direct recursion is a property of one function, not an architectural
// cycle: it goes to the compact recursion= line, never a "x -> x" row.
TEST(CodeInsightGraphSignals, RecursionIsReportedApartFromCycles) {
    auto dir = lci::test::unique_temp_dir("lci_recursion_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "g.go");
        f << "package main\n\n"
             "func fact(n int) int { if n <= 1 { return 1 }; "
             "return fact(n-1) }\n"
             "func a1() int { return a2() }\n"
             "func a2() int { return a1() }\n"
             "func main() { _ = fact(3) + a1() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    auto cpos = result.text.find("== CYCLES ==");
    ASSERT_NE(cpos, std::string::npos) << result.text;
    EXPECT_EQ(result.text.find("fact -> fact"), std::string::npos)
        << result.text;
    auto rpos = result.text.find("recursion=", cpos);
    ASSERT_NE(rpos, std::string::npos) << result.text;
    EXPECT_NE(result.text.find("fact", rpos), std::string::npos);
    // The genuine multi-node cycle still shows.
    EXPECT_NE(result.text.find("a1 -> a2 -> a1", cpos), std::string::npos);

    std::filesystem::remove_all(dir);
}

// The `size -> size` false-cycle class: a method calling a same-named method
// through a member of an unindexed type must produce neither a cycle nor a
// recursion entry (discrimination test for the foreign_receiver gate).
TEST(CodeInsightGraphSignals, SameNamedMethodThroughMemberIsNotACycle) {
    auto dir = lci::test::unique_temp_dir("lci_selfloop_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "t.go");
        // tracker.files is an external set type; files.size() resolves by
        // bare name and used to link back to Tracker.size itself.
        f << "package main\n\n"
             "type Tracker struct { files ExternalSet }\n"
             "func (t Tracker) size() int { return t.files.size() }\n"
             "func main() { var t Tracker; _ = t.size() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_EQ(result.text.find("size -> size"), std::string::npos)
        << result.text;
    // Not recursion either — the call goes through a foreign member.
    auto rpos = result.text.find("recursion=");
    if (rpos != std::string::npos) {
        EXPECT_EQ(result.text.find("size", rpos), std::string::npos)
            << result.text;
    }

    std::filesystem::remove_all(dir);
}

// -- Entry-point pins ---------------------------------------------------------
// ENTRY POINTS is authoritative only when grounded: author annotations or a
// framework signature seat the real front door first; without either the
// section labels itself heuristic and asks for annotations.

namespace {
struct InsightCorpus {
    std::filesystem::path dir;
    explicit InsightCorpus(const char* tag) {
        dir = lci::test::unique_temp_dir(tag);
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
    }
    ~InsightCorpus() { std::filesystem::remove_all(dir); }
    void write(const char* name, const std::string& content) {
        std::ofstream f(dir / name);
        f << content;
    }
};
}  // namespace

TEST(CodeInsightEntryPins, HeuristicListSaysSoAndAsksForAnnotations) {
    InsightCorpus c("lci_entry_heuristic_");
    c.write("g.go",
            "package main\n\n"
            "func Frobnicate() int { return 1 }\n"
            "func main() { _ = Frobnicate() }\n");

    Config config;
    config.project.root = c.dir.string();
    MasterIndex indexer(config);
    ASSERT_TRUE(indexer.index_directory(c.dir.string()));
    CodebaseIntelligenceEngine engine;

    auto result = handle_code_insight({}, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("confidence=heuristic"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("@lci:entry"), std::string::npos);
}

TEST(CodeInsightEntryPins, ConfigPinsSeatFirstWithAnnotatedConfidence) {
    InsightCorpus c("lci_entry_config_");
    c.write("g.go",
            "package main\n\n"
            "func Alpha() int { return 1 }\n"
            "func Beta() int { return Alpha() }\n"
            "func Zulu() int { return Beta() }\n"
            "func main() { _ = Zulu() }\n");

    Config config;
    config.project.root = c.dir.string();
    config.insight.entry_points = {"Zulu"};
    MasterIndex indexer(config);
    ASSERT_TRUE(indexer.index_directory(c.dir.string()));
    CodebaseIntelligenceEngine engine;

    auto result = handle_code_insight({}, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("confidence=annotated"), std::string::npos)
        << result.text;
    EXPECT_EQ(result.text.find("hint=ranked exports"), std::string::npos);
    // The pinned symbol leads the api list.
    auto ep = result.text.find("== ENTRY POINTS ==");
    ASSERT_NE(ep, std::string::npos);
    auto first_api = result.text.find("api: ", ep);
    ASSERT_NE(first_api, std::string::npos);
    EXPECT_EQ(result.text.substr(first_api + 5, 4), "Zulu") << result.text;
}

TEST(CodeInsightEntryPins, FrameworkSignatureMatchesGoModuleIdentity) {
    InsightCorpus c("lci_entry_fw_");
    c.write("go.mod", "module github.com/go-chi/chi/v5\n\ngo 1.21\n");
    c.write("g.go",
            "package chi\n\n"
            "func NewRouter() int { return 1 }\n"
            "func Aardvark() int { return NewRouter() }\n");

    Config config;
    config.project.root = c.dir.string();
    MasterIndex indexer(config);
    ASSERT_TRUE(indexer.index_directory(c.dir.string()));
    CodebaseIntelligenceEngine engine;

    auto result = handle_code_insight({}, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("confidence=framework"), std::string::npos)
        << result.text;
    auto ep = result.text.find("== ENTRY POINTS ==");
    ASSERT_NE(ep, std::string::npos);
    auto first_api = result.text.find("api: ", ep);
    ASSERT_NE(first_api, std::string::npos);
    EXPECT_EQ(result.text.substr(first_api + 5, 9), "NewRouter") << result.text;
}

// Pinned trivially-named symbols keep their seats (guzzle's get/post verbs
// ARE its front door) while unpinned trivial names still demote.
TEST(CodeInsightEntryPins, PinnedTrivialNamesAreNotDemoted) {
    InsightCorpus c("lci_entry_trivial_");
    c.write("g.go",
            "package main\n\n"
            "func Get() int { return 1 }\n"
            "func Weird() int { return Get() }\n"
            "func main() { _ = Weird() }\n");

    Config config;
    config.project.root = c.dir.string();
    config.insight.entry_points = {"Get"};
    MasterIndex indexer(config);
    ASSERT_TRUE(indexer.index_directory(c.dir.string()));
    CodebaseIntelligenceEngine engine;

    auto result = handle_code_insight({}, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    auto ep = result.text.find("== ENTRY POINTS ==");
    ASSERT_NE(ep, std::string::npos);
    auto first_api = result.text.find("api: ", ep);
    ASSERT_NE(first_api, std::string::npos);
    EXPECT_EQ(result.text.substr(first_api + 5, 3), "Get") << result.text;
}

// Layer violation: a Data-layer function calling a Presentation-layer function
// is an upward call against the architecture and must be flagged.
TEST(CodeInsightLayers, FlagsUpwardCall) {
    auto dir = lci::test::unique_temp_dir("lci_layers_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "g.go");
        // saveRecord -> Data Layer (save*). render* -> Presentation.
        // The flow-evidence gate (2026-08-31) reports an upward edge only
        // where downward flow dominates the layer pair (>=4 edges, 3:1), so
        // the fixture establishes real Presentation->Data layering first and
        // then inverts one edge.
        f << "package main\n\n"
             "func saveA() int { return 1 }\n"
             "func saveB() int { return 1 }\n"
             "func saveC() int { return 1 }\n"
             "func saveD() int { return 1 }\n"
             "func renderView() int { return saveA() + saveB() + saveC() + saveD() }\n"
             "func saveRecord() int { return renderView() }\n"
             "func main() { _ = saveRecord() + renderView() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    ASSERT_NE(result.text.find("== LAYER VIOLATIONS =="), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("saveRecord"), std::string::npos);
    EXPECT_NE(result.text.find("renderView"), std::string::npos);

    std::filesystem::remove_all(dir);
}

// ANA-5: depth is the layer's rank in the DECLARED dependency order, not its
// alphabetical rank. A Domain -> Presentation call is an upward violation; at
// HEAD the alphabetical depth (Data 1, Domain 2, Presentation 4) reads the
// edge as downward and it is missed. Infrastructure is checked too (HEAD
// returns depth -1 for it and skips every Infrastructure edge).
TEST(CodeInsightLayers, DomainToPresentationIsAViolation) {
    auto dir = lci::test::unique_temp_dir("lci_layers_ana5_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "g.go");
        // Presentation -> Domain downward flow (5 edges) establishes the pair,
        // with one inverted Domain -> Presentation edge.
        f << "package main\n\n"
             "func validateA() int { return 1 }\n"
             "func validateB() int { return 1 }\n"
             "func validateC() int { return 1 }\n"
             "func validateD() int { return 1 }\n"
             "func renderView() int { return validateA() + validateB() + validateC() + validateD() }\n"
             "func validateReport() int { return renderView() }\n"
             "func main() { _ = validateReport() + renderView() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    ASSERT_NE(result.text.find("== LAYER VIOLATIONS =="), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("validateReport [Domain Layer]"), std::string::npos)
        << "Domain -> Presentation must be reported as an upward violation: "
        << result.text;
    EXPECT_NE(result.text.find("renderView [Presentation Layer]"),
              std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

// Infrastructure is a ranked layer, not an unknown. At HEAD
// layer_depth("Infrastructure Layer") == -1 exempts every Infrastructure edge
// from the violation check, so an Infrastructure -> Domain upward call (the
// deepest layer reaching back to a shallower one) is silently missed. Under
// the one declared order Infrastructure is deepest and this IS a violation.
TEST(CodeInsightLayers, InfrastructureLayerIsRankedAndChecked) {
    auto dir = lci::test::unique_temp_dir("lci_layers_infra_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "g.go");
        // Downward Domain -> Infrastructure flow (5 edges: httpClient* live in
        // Infrastructure, validate* in Domain) establishes the pair, then one
        // inverted Infrastructure -> Domain edge.
        f << "package main\n\n"
             "func httpClientA() int { return 1 }\n"
             "func httpClientB() int { return 1 }\n"
             "func httpClientC() int { return 1 }\n"
             "func httpClientD() int { return 1 }\n"
             "func validateInput() int { return httpClientA() + httpClientB() + httpClientC() + httpClientD() }\n"
             "func httpFetch() int { return validateInput() }\n"
             "func main() { _ = httpFetch() + validateInput() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    ASSERT_NE(result.text.find("== LAYER VIOLATIONS =="), std::string::npos)
        << "Infrastructure edges must be checked, not skipped: " << result.text;
    EXPECT_NE(result.text.find("httpFetch [Infrastructure Layer]"),
              std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

// The complement: with NO established downward flow between two labels, a
// single upward edge is more likely a mislabeled helper than architecture —
// the audits measured 3/6 reported violations as fabricated. Withhold it.
TEST(CodeInsightLayers, WithholdsUpwardCallWithoutFlowEvidence) {
    auto dir = lci::test::unique_temp_dir("lci_layers_noev_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "g.go");
        f << "package main\n\n"
             "func renderView() int { return 1 }\n"
             "func saveRecord() int { return renderView() }\n"
             "func main() { _ = saveRecord() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_EQ(result.text.find("saveRecord [Data Layer]"), std::string::npos)
        << "upward edge without dominance evidence must be withheld";

    std::filesystem::remove_all(dir);
}

// Brokers must never print a degenerate all-0.00 leaderboard: scores are
// emitted relative to the top broker, so the first row is always 1.00.
TEST(CodeInsightGraphSignals, BrokerScoresAreRelativeNotDegenerate) {
    auto dir = lci::test::unique_temp_dir("lci_broker_scale_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "g.go");
        // Two mutually-recursive groups bridged by a2: a2 is the top broker.
        f << "package main\n\n"
             "func a1() int { return a2() }\n"
             "func a2() int { return a1() + b1() }\n"
             "func b1() int { return b2() }\n"
             "func b2() int { return b1() }\n"
             "func main() { _ = a1() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;  // overview
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    auto bpos = result.text.find("brokers:");
    ASSERT_NE(bpos, std::string::npos) << result.text;
    // Top row is the reference point: relative score 1.00.
    EXPECT_NE(result.text.find("betweenness=1.00", bpos), std::string::npos)
        << result.text;
    // A leaderboard where every row rounds to zero is a false signal.
    auto line_end = result.text.find('\n', bpos + 9);
    auto first_row_end = result.text.find('\n', line_end + 1);
    std::string first_row =
        result.text.substr(line_end + 1, first_row_end - line_end - 1);
    EXPECT_EQ(first_row.find("betweenness=0.00"), std::string::npos)
        << first_row;

    std::filesystem::remove_all(dir);
}

// Cycles must be actionable: member chain with an explicit loop-back plus the
// file the cycle lives in, not a bare name soup.
TEST(CodeInsightGraphSignals, CyclesEmitMemberChainAndFile) {
    auto dir = lci::test::unique_temp_dir("lci_cycle_emit_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "ring.go");
        f << "package main\n\n"
             "func a1() int { return a2() }\n"
             "func a2() int { return a1() }\n"
             "func main() { _ = a1() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    auto cpos = result.text.find("== CYCLES ==");
    ASSERT_NE(cpos, std::string::npos) << result.text;
    EXPECT_NE(result.text.find("a1 -> a2 -> a1 (ring.go)", cpos),
              std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

// A middleware calling the next handler in the chain is the definitional shape
// of the pattern, not an architecture violation — whitelist it.
TEST(CodeInsightLayers, MiddlewareChainCallsAreNotViolations) {
    auto dir = lci::test::unique_temp_dir("lci_layers_mw_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "mw.go");
        // saveMiddleware -> Data Layer (save*); renderView -> Presentation.
        // Upward by layer depth, but the caller is a middleware: exempt.
        // saveRecord -> renderNext: callee is a next-handler dispatch: exempt.
        f << "package main\n\n"
             "func renderView() int { return 1 }\n"
             "func saveMiddleware() int { return renderView() }\n"
             "func renderNext() int { return 2 }\n"
             "func saveRecord() int { return renderNext() }\n"
             "func main() { _ = saveMiddleware() + saveRecord() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_EQ(result.text.find("== LAYER VIOLATIONS =="), std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

// Library-shaped corpora: the exported public surface (factories first, root
// package first) leads ENTRY POINTS; main() binaries move to a `binaries:`
// sub-line and stop eating api slots.
TEST(CodeInsightEntryPoints, LibraryApiLeadsAndBinariesAreSubLine) {
    auto dir = lci::test::unique_temp_dir("lci_entrypoints_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir / "cmd" / "server");
    {
        std::ofstream f(dir / "router.go");
        f << "package chi\n\n"
             "func NewRouter() int { return 0 }\n"
             "func Handle() int { return NewRouter() }\n";
    }
    {
        std::ofstream f(dir / "cmd" / "server" / "main.go");
        f << "package main\n\n"
             "func main() { }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    auto epos = result.text.find("== ENTRY POINTS ==");
    ASSERT_NE(epos, std::string::npos) << result.text;
    auto api_pos = result.text.find("api: NewRouter", epos);
    auto bin_pos = result.text.find("binaries:", epos);
    ASSERT_NE(api_pos, std::string::npos) << result.text;
    ASSERT_NE(bin_pos, std::string::npos) << result.text;
    // The public surface leads; binaries are a trailing sub-line.
    EXPECT_LT(api_pos, bin_pos) << result.text;
    // main() no longer occupies an api slot.
    EXPECT_EQ(result.text.find("main: main", epos), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("cmd/server/main.go", epos), std::string::npos)
        << result.text;

    std::filesystem::remove_all(dir);
}

// Flagship: label-coherent communities. A Louvain community whose members all
// carry the same propagated @lci: label is reported as a named domain. Crosses
// graph structure (CallGraph) with propagated semantics (GraphPropagator).
TEST(CodeInsightLabelCoherence, ClustersGetDomainFromPropagatedLabels) {
    auto dir = lci::test::unique_temp_dir("lci_labelcoh_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "g.go");
        f << "package main\n\n"
             "func a1() int { return a2() }\n"
             "func a2() int { return a1() + b1() }\n"
             "func b1() int { return b2() }\n"
             "func b2() int { return b1() }\n"
             "func main() { _ = a1() }\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    CodebaseIntelligenceEngine engine;

    // Seed every function with the domain label "core", then propagate, so each
    // detected community is fully coherent on it.
    GraphPropagator propagator(&indexer.ref_tracker());
    auto snapshot = indexer.ref_tracker().pin();
    for (const char* name : {"a1", "a2", "b1", "b2"}) {
        for (const auto& es : snapshot->find_symbols_by_name(name))
            propagator.seed_label(es->id, "core", 1.0);
    }
    propagator.propagate();

    nlohmann::json params;  // overview
    auto result =
        handle_code_insight(params, engine, indexer, nullptr, &propagator);
    ASSERT_FALSE(result.is_error) << result.text;
    ASSERT_NE(result.text.find("== CLUSTERS =="), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("domain=core"), std::string::npos)
        << "communities should be labeled with the propagated domain\n"
        << result.text;

    std::filesystem::remove_all(dir);
}

// =============================================================================
// Error-handling / resource sections (== ERROR HANDLING == etc.)
// =============================================================================

// Real corpus + hand-driven analyzer records keyed to the indexed symbols'
// file:line (the extractor-side detection is covered by
// side_effect_extraction_test.cpp; these tests lock rollup + emission).
class ErrorHandlingSectionTest : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_eh_section_test_");
        std::filesystem::create_directories(temp_dir_);

        write_file(temp_dir_ / "main.go",
                   "package main\n"
                   "\n"
                   "func swallowIt() {\n"
                   "}\n"
                   "\n"
                   "func leakIt() {\n"
                   "}\n"
                   "\n"
                   "func funnelIt() {\n"
                   "}\n"
                   "\n"
                   "func PublicEntry() {\n"
                   "\tswallowIt()\n"
                   "\tfunnelIt()\n"
                   "}\n");
        // Same finding in a test path: must never score (production-only).
        write_file(temp_dir_ / "util_test.go",
                   "package main\n"
                   "\n"
                   "func helperSwallow() {\n"
                   "}\n");

        Config config;
        config.project.root = temp_dir_.string();
        // The error-handling report is beta and ships dark; these fixtures
        // exercise analysis handlers, so flip the gate on.
        config.insight.error_report = "on";
        indexer_ = std::make_unique<MasterIndex>(config);
        ASSERT_TRUE(indexer_->index_directory(temp_dir_.string()));
        engine_ = std::make_unique<CodebaseIntelligenceEngine>();

        analyzer_ = std::make_unique<SideEffectAnalyzer>("go");
        // generic_string(), not string(): the extractor feeds the analyzer
        // the index's generic spelling, so a native path here would key the
        // findings under a name the report can never join back.
        std::string main_path = (temp_dir_ / "main.go").generic_string();
        std::string test_path = (temp_dir_ / "util_test.go").generic_string();
        // These are top-level Go `func` declarations: the extractor seats them
        // at start column 1 (start.column + 1), and error_handling joins the
        // record by the index symbol's real column. Key the fabricated records
        // at that same column so the (file,line,column) key matches — a
        // column-0 record would be invisible to the report, as it is in
        // production for any indented or same-line function.
        constexpr int kTopLevelCol = 1;

        analyzer_->begin_function("swallowIt", main_path, 3, 4, kTopLevelCol);
        CatchSiteInfo site;
        site.line = 3;
        site.body_empty = true;
        analyzer_->record_catch(site);
        analyzer_->end_function();

        analyzer_->begin_function("leakIt", main_path, 6, 7, kTopLevelCol);
        analyzer_->record_call_site_resources("Open", 6, false);
        analyzer_->end_function();

        // A cause-loss funnel: rethrows, but the new error never chains the
        // cause. Seeds the api-reaches-cause-loss exposure via PublicEntry.
        analyzer_->begin_function("funnelIt", main_path, 9, 10, kTopLevelCol);
        CatchSiteInfo funnel;
        funnel.line = 9;
        funnel.has_rethrow = true;
        funnel.has_other_call = true;
        analyzer_->record_catch(funnel);
        analyzer_->end_function();

        // The caller must be a scored unit for exposure to name it.
        analyzer_->begin_function("PublicEntry", main_path, 12, 15, kTopLevelCol);
        analyzer_->end_function();

        analyzer_->begin_function("helperSwallow", test_path, 3, 4, kTopLevelCol);
        analyzer_->record_catch(site);
        analyzer_->end_function();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    static void write_file(const std::filesystem::path& path,
                           const std::string& content) {
        std::ofstream out(path);
        out << content;
    }

    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<CodebaseIntelligenceEngine> engine_;
    std::unique_ptr<SideEffectAnalyzer> analyzer_;
};

TEST_F(ErrorHandlingSectionTest, OverviewEmitsBothSectionsAfterHealth) {
    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, *indexer_,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error) << result.text;
    auto health = result.text.find("== HEALTH ==");
    auto eh = result.text.find("== ERROR HANDLING ==");
    auto res = result.text.find("== RESOURCE MANAGEMENT ==");
    ASSERT_NE(health, std::string::npos);
    ASSERT_NE(eh, std::string::npos);
    ASSERT_NE(res, std::string::npos);
    EXPECT_LT(health, eh);
    EXPECT_LT(eh, res);
    // LOAD BEARING (when present) comes after both.
    auto lb = result.text.find("== LOAD BEARING ==");
    if (lb != std::string::npos) EXPECT_LT(res, lb);
}

TEST_F(ErrorHandlingSectionTest, ZeroSignalRendersNAInsteadOfPerfectScore) {
    // The pgvector defect: the C classifier saw no ereport/elog error flow,
    // so every counter was zero — and the rollup awarded a perfect 10.00
    // over nothing. Zero observed signal must render as n/a, not as the
    // best possible score.
    SideEffectAnalyzer plain("go");
    // generic_string() for the same reason as the fixture's paths: the
    // report joins findings back through the index's generic spelling.
    // Column 1 = the real top-level `func` start column the report joins on.
    std::string main_path = (temp_dir_ / "main.go").generic_string();
    plain.begin_function("PublicEntry", main_path, 12, 15, 1);
    plain.end_function();

    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, *indexer_, &plain);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find(
                  "score=n/a signal=none (no error-flow constructs"),
              std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find(
                  "score=n/a signal=none (no resource acquisitions"),
              std::string::npos)
        << result.text;
    // Neither section may carry a numeric score when there is no signal
    // (HEALTH's own score=10.00/10 line is a different metric and fine).
    auto eh = result.text.find("== ERROR HANDLING ==");
    ASSERT_NE(eh, std::string::npos);
    EXPECT_EQ(result.text.find("score=10.00", eh), std::string::npos)
        << result.text;
}

TEST_F(ErrorHandlingSectionTest, SummaryLineCarriesBothScores) {
    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, *indexer_,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("error_handling="), std::string::npos);
    EXPECT_NE(result.text.find(" resources="), std::string::npos);
}

TEST_F(ErrorHandlingSectionTest, FindingsCarryFileLineAndSignal) {
    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, *indexer_,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("empty-catch: swallowIt (main.go:3)"),
              std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("leak-no-release: leakIt (main.go:6)"),
              std::string::npos)
        << result.text;
}

TEST_F(ErrorHandlingSectionTest, TestPathFindingsNeverScore) {
    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, *indexer_,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error);
    EXPECT_EQ(result.text.find("helperSwallow"), std::string::npos)
        << result.text;
}

TEST_F(ErrorHandlingSectionTest, SectionsSkippedWhenAnalyzerEmpty) {
    SideEffectAnalyzer empty("go");
    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, *indexer_, &empty);
    ASSERT_FALSE(result.is_error);
    EXPECT_EQ(result.text.find("== ERROR HANDLING =="), std::string::npos);
    EXPECT_EQ(result.text.find("== RESOURCE MANAGEMENT =="),
              std::string::npos);
}

TEST_F(ErrorHandlingSectionTest, DetailedErrorsListsAllFindings) {
    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "errors";
    auto result = handle_code_insight(params, *engine_, *indexer_,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("== ERROR HANDLING =="), std::string::npos);
    EXPECT_NE(result.text.find("empty-catch"), std::string::npos);
}

TEST_F(ErrorHandlingSectionTest, DetailedResourcesListsAllFindings) {
    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "resources";
    auto result = handle_code_insight(params, *engine_, *indexer_,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("== RESOURCE MANAGEMENT =="),
              std::string::npos);
    EXPECT_NE(result.text.find("leak-no-release"), std::string::npos);
}

// Purity must count only the analysis-set files — it previously tallied
// EVERY indexed file (tests included), so its total disagreed with every
// other section's population by up to 8x (fastapi: 4589 vs symbols=562).
TEST_F(ErrorHandlingSectionTest, PurityCountsOnlyAnalysisScope) {
    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, *indexer_,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error) << result.text;
    // 4 production records (swallowIt/leakIt/funnelIt/PublicEntry); the
    // util_test.go record (helperSwallow) must not count.
    EXPECT_NE(result.text.find("total=4 "), std::string::npos) << result.text;
}

TEST_F(ErrorHandlingSectionTest, DetailedErrorsSaysWhyWithoutRecords) {
    // Unpopulated analyzer: stay loud (an empty section would read as "no
    // findings") via available=false + reason, without the error flag.
    SideEffectAnalyzer empty("go");
    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "errors";
    auto result = handle_code_insight(params, *engine_, *indexer_, &empty);
    EXPECT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("available=false"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("unpopulated"), std::string::npos);
    EXPECT_EQ(result.text.find("== ERROR HANDLING =="), std::string::npos);
}

TEST_F(ErrorHandlingSectionTest, SideEffectsSummaryCarriesJsonTwin) {
    nlohmann::json params;
    params["mode"] = "summary";
    auto result = handle_side_effects(params, *analyzer_, indexer_.get());
    ASSERT_FALSE(result.is_error);
    auto json = nlohmann::json::parse(result.text);
    ASSERT_TRUE(json.contains("error_handling")) << result.text;
    ASSERT_TRUE(json.contains("resources"));
    EXPECT_EQ(json["error_handling"]["swallow_sites"].get<int>(), 1);
    EXPECT_GE(json["error_handling"]["findings"].size(), 1u);
    EXPECT_EQ(json["resources"]["acquisitions"].get<int>(), 1);
    // Location always carries the file name (D6 lesson).
    auto loc = json["error_handling"]["findings"][0]["location"]
                   .get<std::string>();
    EXPECT_NE(loc.find("main.go:"), std::string::npos);
}

TEST_F(ErrorHandlingSectionTest, ExposureCarriesLogAnnotationAndFunnels) {
    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, *indexer_,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error) << result.text;
    // PublicEntry -> swallowIt: an empty catch logs nothing.
    EXPECT_NE(result.text.find("api-reaches-swallow: PublicEntry"),
              std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("log=none"), std::string::npos) << result.text;
    // PublicEntry -> funnelIt: the error surfaces renamed and chainless.
    EXPECT_NE(result.text.find("api-reaches-cause-loss: PublicEntry"),
              std::string::npos)
        << result.text;
}

TEST_F(ErrorHandlingSectionTest, DensityLineDeSaturatesTheScore) {
    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, *indexer_,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error);
    EXPECT_NE(result.text.find("density: findings="), std::string::npos)
        << result.text;
    // 10.00 is reserved for zero findings; this corpus has findings.
    auto eh = result.text.find("== ERROR HANDLING ==");
    auto res = result.text.find("== RESOURCE MANAGEMENT ==");
    ASSERT_NE(eh, std::string::npos);
    ASSERT_NE(res, std::string::npos);
    std::string eh_section = result.text.substr(eh, res - eh);
    EXPECT_EQ(eh_section.find("score=10.00"), std::string::npos)
        << eh_section;
}

// -- The beta gate ------------------------------------------------------------

TEST_F(ErrorHandlingSectionTest, BetaGateOffHidesEverySurface) {
    Config off_cfg;
    off_cfg.project.root = temp_dir_.string();  // error_report stays "off"
    MasterIndex off_index(off_cfg);
    ASSERT_TRUE(off_index.index_directory(temp_dir_.string()));

    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, off_index,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_EQ(result.text.find("== ERROR HANDLING =="), std::string::npos);
    EXPECT_EQ(result.text.find("== RESOURCE MANAGEMENT =="),
              std::string::npos);
    EXPECT_EQ(result.text.find("error_handling="), std::string::npos);

    // The JSON twin goes dark too.
    nlohmann::json sp;
    sp["mode"] = "summary";
    auto summary = handle_side_effects(sp, *analyzer_, &off_index);
    ASSERT_FALSE(summary.is_error);
    auto json = nlohmann::json::parse(summary.text);
    EXPECT_FALSE(json.contains("error_handling")) << summary.text;
}

TEST_F(ErrorHandlingSectionTest, BetaGateOffRefusesDetailedErrors) {
    Config off_cfg;
    off_cfg.project.root = temp_dir_.string();
    MasterIndex off_index(off_cfg);
    ASSERT_TRUE(off_index.index_directory(temp_dir_.string()));

    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "errors";
    auto result = handle_code_insight(params, *engine_, off_index,
                                      analyzer_.get());
    // Config-gated-off is a definitive not-available answer, not an error:
    // a successful LCF block that still names the gate and how to open it.
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("available=false"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("BETA"), std::string::npos) << result.text;
    EXPECT_NE(result.text.find("error_report"), std::string::npos);
    // No report data alongside the not-applicable marker.
    EXPECT_EQ(result.text.find("== ERROR HANDLING =="), std::string::npos);
}

TEST_F(ErrorHandlingSectionTest, CaptureModeWritesTheFullReportToStateDir) {
    auto state_dir = temp_dir_ / "state";
    ::setenv("XDG_STATE_HOME", state_dir.string().c_str(), 1);

    Config cap_cfg;
    cap_cfg.project.root = temp_dir_.string();
    cap_cfg.insight.error_report = "capture";
    MasterIndex cap_index(cap_cfg);
    ASSERT_TRUE(cap_index.index_directory(temp_dir_.string()));

    // Capture publishes nothing in-band...
    nlohmann::json params;
    auto result = handle_code_insight(params, *engine_, cap_index,
                                      analyzer_.get());
    ASSERT_FALSE(result.is_error);
    EXPECT_EQ(result.text.find("== ERROR HANDLING =="), std::string::npos);

    // ...and writes the full untruncated report to the state dir.
    std::string path =
        write_error_report_capture(cap_index, analyzer_.get());
    ::unsetenv("XDG_STATE_HOME");
    ASSERT_FALSE(path.empty());
    std::ifstream f(path);
    ASSERT_TRUE(f.good()) << path;
    std::stringstream ss;
    ss << f.rdbuf();
    std::string report = ss.str();
    EXPECT_NE(report.find("beta capture"), std::string::npos);
    EXPECT_NE(report.find("== ERROR HANDLING =="), std::string::npos);
    EXPECT_NE(report.find("== RESOURCE MANAGEMENT =="), std::string::npos);
    EXPECT_NE(report.find("empty-catch: swallowIt"), std::string::npos);

    // "on" and "off" never write.
    EXPECT_TRUE(write_error_report_capture(*indexer_, analyzer_.get())
                    .empty());
}

// =============================================================================
// Registration test
// =============================================================================

TEST(RegisterAnalysisHandlers, RegistersWithoutCrash) {
    Config config;
    config.project.root = "/tmp";
    McpServer server(config);

    register_analysis_handlers(server, nullptr, nullptr, nullptr, nullptr,
                               nullptr);
    // Registers exactly its 3 tools (semantic_annotations, side_effects,
    // code_insight) — no stub registrar runs first anymore.
    EXPECT_EQ(server.tool_count(), 3u);
}

TEST(RegisterAnalysisHandlers, NullAnnotatorReturnsError) {
    Config config;
    config.project.root = "/tmp";
    McpServer server(config);
    register_analysis_handlers(server, nullptr, nullptr, nullptr, nullptr,
                               nullptr);

    // The last 3 tools should be our handlers
    size_t count = server.tool_count();
    ASSERT_GE(count, 3u);
}

// =============================================================================
// SameNameCallGrouping — precomputed same-name call split
// =============================================================================

namespace {

Symbol snc_sym(const std::string& name, SymbolType type, int line,
               bool decl_only = false) {
    Symbol s;
    s.name = name;
    s.type = type;
    s.file_id = 1;
    s.line = line;
    s.column = 0;
    s.end_line = line;
    s.end_column = 80;
    s.declaration_only = decl_only;
    s.abstract_method = decl_only;
    return s;
}

}  // namespace

// The grouping must classify each same-name call site under the ANA-8
// evidence rule: a call resolved to a bodiless DECLARATION is dynamic, and so
// is an unresolved foreign-receiver call whose name matches such a declaration
// (an interface method reached through an untyped receiver). An unresolved
// foreign-receiver call with NO declaration behind its name is unresolved —
// the receiver type is unknown, not provably dynamic — which is where the
// grouping deliberately stops mirroring Snapshot::classify_same_name_calls
// (that older split still treats every foreign receiver as dynamic).
TEST(SameNameCallGrouping, ClassifiesDynamicFromDeclarationEvidence) {
    ReferenceTracker rt;
    std::vector<Symbol> symbols = {
        snc_sym("DeclFunc", SymbolType::Function, 1, /*decl_only=*/true),
        snc_sym("Iface", SymbolType::Method, 2, /*decl_only=*/true),
        snc_sym("RealFunc", SymbolType::Function, 5),
        snc_sym("caller", SymbolType::Function, 10),
    };
    std::vector<Reference> refs;
    auto add_call = [&](const std::string& name, int line, bool foreign) {
        Reference r;
        r.type = ReferenceType::Call;
        r.referenced_name = name;
        r.file_id = 1;
        r.line = line;
        r.column = 0;
        r.foreign_receiver = foreign;
        refs.push_back(std::move(r));
    };
    add_call("DeclFunc", 11, false);    // resolves to decl-only -> dynamic
    add_call("recv.Iface", 12, true);   // foreign, Iface is decl-only -> dynamic
    add_call("recv.Dyn", 13, true);     // foreign, no declaration -> unresolved
    add_call("other.Dyn", 14, true);    // same tail, another receiver
    add_call("Bare", 15, false);        // bare unresolved
    add_call("RealFunc", 16, false);    // resolves to a body -> not counted
    std::vector<ScopeInfo> scopes;
    rt.process_file(1, "f.go", symbols, refs, scopes);
    rt.process_all_references();

    auto snap = rt.pin();
    auto grouping = SameNameCallGrouping::build(*snap);
    EXPECT_EQ(grouping.lookup("DeclFunc").dynamic, 1);
    EXPECT_EQ(grouping.lookup("Iface").dynamic, 1);
    EXPECT_EQ(grouping.lookup("Iface").unresolved, 0);
    EXPECT_EQ(grouping.lookup("Dyn").dynamic, 0);
    EXPECT_EQ(grouping.lookup("Dyn").unresolved, 2);
    EXPECT_EQ(grouping.lookup("Bare").unresolved, 1);
    EXPECT_EQ(grouping.lookup("RealFunc").total(), 0);
    EXPECT_EQ(grouping.lookup("absent").total(), 0);
}

// The quadratic this replaces: unified/deadcode modes classified every
// zero-in-degree candidate with classify_same_name_calls, a full scan of all
// refs per call — O(candidates x refs). With the precomputed grouping the
// per-candidate cost is O(1) after one O(refs) build, so 10x the candidates
// on the same 200k-ref snapshot must cost well under 10x the time
// (best-of-3; a scaling RATIO, never an absolute bound).
TEST(SameNameCallGrouping, ScalesWithSnapshotSizeNotCandidates) {
    ReferenceTracker rt;
    rt.set_bulk_indexing(true);
    constexpr int kCandidates = 2000;
    constexpr int kRefs = 200000;
    std::vector<Symbol> symbols;
    symbols.reserve(kCandidates);
    for (int i = 0; i < kCandidates; ++i) {
        symbols.push_back(
            snc_sym("cand" + std::to_string(i), SymbolType::Function, i + 1));
    }
    std::vector<Reference> refs;
    refs.reserve(kRefs);
    for (int i = 0; i < kRefs; ++i) {
        Reference r;
        r.type = ReferenceType::Call;
        r.referenced_name = "cand" + std::to_string(i % kCandidates);
        r.file_id = 1;
        r.line = i + 1;
        r.column = 0;
        r.foreign_receiver = (i % 3 == 0);
        refs.push_back(std::move(r));
    }
    std::vector<ScopeInfo> scopes;
    rt.process_file(1, "big.go", symbols, refs, scopes);
    rt.set_bulk_indexing(false);
    auto snap = rt.pin();

    // What the deadcode/unified loops do per run: build the grouping once,
    // then classify each zero-in-degree candidate.
    auto run = [&](int n_candidates) {
        auto t0 = std::chrono::steady_clock::now();
        auto g = SameNameCallGrouping::build(*snap);
        long long total = 0;
        for (int i = 0; i < n_candidates; ++i) {
            total += g.lookup("cand" + std::to_string(i)).total();
        }
        auto t1 = std::chrono::steady_clock::now();
        EXPECT_GT(total, 0);  // the lookups saw real data
        return std::chrono::duration<double>(t1 - t0).count();
    };
    auto best_of = [&](int n) {
        double best = std::numeric_limits<double>::max();
        for (int rep = 0; rep < 3; ++rep) best = std::min(best, run(n));
        return best;
    };
    double t200 = best_of(200);
    double t2000 = best_of(2000);
    EXPECT_LT(t2000, t200 * 10.0)
        << "2000 candidates took " << (t2000 / t200)
        << "x the 200-candidate time on the same 200k-ref snapshot";
}

namespace {

// Outer git repo whose tracked subdirectory `sub/` is the project root —
// the monorepo shape the impact and hotspot gates accept via tracks_any.
// Git reports every path repo-relative ("sub/main.go"); the index spells
// them under the project root.
std::filesystem::path make_subdir_project_repo(const std::string& slug) {
    namespace fs = std::filesystem;
    fs::path repo = lci::test::unique_temp_dir(slug);
    fs::remove_all(repo);
    fs::create_directories(repo / "sub");
    EXPECT_TRUE(lci::test::run_git(repo, "init -q"));
    const char* commit =
        "-c user.email=fixture@lci.test -c user.name=lci-fixture "
        "-c commit.gpgsign=false commit -q -m ";
    std::ofstream(repo / "sub" / "main.go")
        << "package main\n\n"
           "func main() { helper() }\n\n"
           "func helper() int {\n"
           "\tif true {\n\t\treturn 1\n\t}\n"
           "\treturn 0\n"
           "}\n";
    EXPECT_TRUE(lci::test::run_git(repo, "add -A"));
    EXPECT_TRUE(lci::test::run_git(repo, std::string(commit) + "one"));
    return repo;
}

}  // namespace

// The impact seed join keyed index symbols by PROJECT-relative path while
// get_changed_scope returns REPO-relative paths, so a project rooted in a
// subdirectory of its repo reported changed_symbols=0 for every edit.
TEST(CodeInsightImpact, SubdirectoryProjectRootSeesItsChanges) {
    namespace fs = std::filesystem;
    fs::path repo = make_subdir_project_repo("lci_impact_subdir_");
    // WIP edit inside helper's body.
    std::ofstream(repo / "sub" / "main.go")
        << "package main\n\n"
           "func main() { helper() }\n\n"
           "func helper() int {\n"
           "\tif true {\n\t\treturn 2\n\t}\n"
           "\treturn 0\n"
           "}\n";

    Config config;
    config.project.root = (repo / "sub").string();
    MasterIndex indexer(config);
    indexer.index_directory(config.project.root);
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    params["mode"] = "detailed";
    params["analysis"] = "impact";
    params["scope"] = "wip";
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("changed_symbols=1 "), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("helper (main.go:5)"), std::string::npos)
        << "locations stay project-relative\n" << result.text;

    fs::remove_all(repo);
}

// The hotspot risk join keyed complexity by PROJECT-relative path while the
// hotspots carry git log's REPO-relative paths, so a subdirectory project
// never printed a RISK MATRIX.
TEST(CodeInsightGitHotspots, SubdirectoryProjectRootGetsARiskMatrix) {
    namespace fs = std::filesystem;
    fs::path repo = make_subdir_project_repo("lci_risk_subdir_");
    // A hotspot needs min_changes=2 commits touching the file.
    std::ofstream(repo / "sub" / "main.go")
        << "package main\n\n"
           "func main() { helper() }\n\n"
           "func helper() int {\n"
           "\tif true {\n\t\treturn 3\n\t}\n"
           "\treturn 0\n"
           "}\n";
    ASSERT_TRUE(lci::test::run_git(
        repo,
        "-c user.email=fixture@lci.test -c user.name=lci-fixture "
        "-c commit.gpgsign=false commit -q -am two"));

    Config config;
    config.project.root = (repo / "sub").string();
    MasterIndex indexer(config);
    indexer.index_directory(config.project.root);
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    params["mode"] = "git_hotspots";
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    ASSERT_NE(result.text.find(" hotspots=1"), std::string::npos)
        << "the fixture must form a hotspot for this test to bite\n"
        << result.text;
    EXPECT_NE(result.text.find("== RISK MATRIX =="), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find("  sub/main.go risk="), std::string::npos)
        << result.text;

    fs::remove_all(repo);
}

// Hotspot history ran `git log` over the whole repo for a project rooted in
// a subdirectory, so busier sibling directories listed files the project
// does not contain and crowded its own files out of the top-N and the risk
// join. The history must stay inside the project's directory.
TEST(CodeInsightGitHotspots, SubdirectoryProjectHistoryStaysInsideTheProject) {
    namespace fs = std::filesystem;
    fs::path repo = make_subdir_project_repo("lci_hotspot_scope_");
    const std::string commit =
        "-c user.email=fixture@lci.test -c user.name=lci-fixture "
        "-c commit.gpgsign=false commit -q -m ";
    fs::create_directories(repo / "other");
    for (int i = 0; i < 2; ++i) {
        std::ofstream(repo / "other" / "busy.go")
            << "package other\n\nfunc Busy() int { return " << i << " }\n";
        ASSERT_TRUE(lci::test::run_git(repo, "add -A"));
        ASSERT_TRUE(lci::test::run_git(repo, commit + "other" +
                                                 std::to_string(i)));
    }
    std::ofstream(repo / "sub" / "main.go")
        << "package main\n\nfunc main() {}\n";
    ASSERT_TRUE(lci::test::run_git(repo, "add -A"));
    ASSERT_TRUE(lci::test::run_git(repo, commit + "sub-two"));

    Config config;
    config.project.root = (repo / "sub").string();
    MasterIndex indexer(config);
    indexer.index_directory(config.project.root);
    CodebaseIntelligenceEngine engine;

    nlohmann::json params;
    params["mode"] = "git_hotspots";
    auto result = handle_code_insight(params, engine, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_EQ(result.text.find("other/busy.go"), std::string::npos)
        << "a file outside the project root was reported\n" << result.text;
    EXPECT_NE(result.text.find("sub/main.go"), std::string::npos)
        << result.text;
    EXPECT_NE(result.text.find(" hotspots=1"), std::string::npos)
        << result.text;

    fs::remove_all(repo);
}

}  // namespace
}  // namespace mcp
}  // namespace lci
