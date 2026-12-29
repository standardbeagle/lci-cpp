#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/analysis/side_effect_analyzer.h>
#include <lci/context_manifest.h>
#include <lci/core/context_lookup.h>
#include <lci/core/portable.h>
#include <lci/idcodec.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/context_manifest_expander.h>
#include <lci/mcp/handlers_context.h>
#include <lci/mcp/server.h>

#include <nlohmann/json.hpp>

#include <absl/container/flat_hash_set.h>

#include "unique_temp.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#ifndef _WIN32
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace lci {
namespace mcp {
namespace {

// =============================================================================
// manifest_to_json / manifest_from_json round-trip tests
// =============================================================================

TEST(ContextManifestJson, RoundTripBasic) {
    ContextManifest m;
    m.task = "refactor login";
    m.project_root = "/home/user/project";
    m.refs.push_back({"auth.go", "Login", {10, 25}, true, {}, "primary", ""});
    m.refs.push_back({"db.go", "GetUser", {}, false, {}, "dependency", ""});

    auto j = manifest_to_json(m);
    ContextManifest out;
    auto err = manifest_from_json(j, out);

    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(out.task, "refactor login");
    EXPECT_EQ(out.project_root, "/home/user/project");
    ASSERT_EQ(out.refs.size(), 2u);
    EXPECT_EQ(out.refs[0].file, "auth.go");
    EXPECT_EQ(out.refs[0].symbol, "Login");
    EXPECT_TRUE(out.refs[0].has_line_range);
    EXPECT_EQ(out.refs[0].line_range.start, 10);
    EXPECT_EQ(out.refs[0].line_range.end, 25);
    EXPECT_EQ(out.refs[0].role, "primary");
    EXPECT_EQ(out.refs[1].file, "db.go");
    EXPECT_EQ(out.refs[1].symbol, "GetUser");
    EXPECT_FALSE(out.refs[1].has_line_range);
    EXPECT_EQ(out.refs[1].role, "dependency");
}

TEST(ContextManifestJson, RoundTripWithExpansions) {
    ContextManifest m;
    m.task = "analyze call tree";
    m.refs.push_back(
        {"handler.go", "ServeHTTP", {}, false,
         {"callers:2", "callees:1", "tests"}, "primary", "main handler"});

    auto j = manifest_to_json(m);
    ContextManifest out;
    auto err = manifest_from_json(j, out);

    EXPECT_TRUE(err.empty()) << err;
    ASSERT_EQ(out.refs.size(), 1u);
    ASSERT_EQ(out.refs[0].expansions.size(), 3u);
    EXPECT_EQ(out.refs[0].expansions[0], "callers:2");
    EXPECT_EQ(out.refs[0].expansions[1], "callees:1");
    EXPECT_EQ(out.refs[0].expansions[2], "tests");
    EXPECT_EQ(out.refs[0].note, "main handler");
}

TEST(ContextManifestJson, MissingRefsReturnsError) {
    nlohmann::json j = {{"task", "test"}};
    ContextManifest out;
    auto err = manifest_from_json(j, out);
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("refs"), std::string::npos);
}

TEST(ContextManifestJson, EmptyRefsArrayIsValid) {
    nlohmann::json j = {{"task", "test"}, {"refs", nlohmann::json::array()}};
    ContextManifest out;
    auto err = manifest_from_json(j, out);
    EXPECT_TRUE(err.empty());
    EXPECT_TRUE(out.refs.empty());
}

// =============================================================================
// validate_manifest tests
// =============================================================================

TEST(ValidateManifest, EmptyRefsIsInvalid) {
    ContextManifest m;
    auto err = validate_manifest(m);
    EXPECT_FALSE(err.empty());
}

TEST(ValidateManifest, RefWithFileIsValid) {
    ContextManifest m;
    m.refs.push_back({"main.go", "", {}, false, {}, "", ""});
    auto err = validate_manifest(m);
    EXPECT_TRUE(err.empty()) << err;
}

TEST(ValidateManifest, RefWithSymbolIsValid) {
    ContextManifest m;
    m.refs.push_back({"", "MyFunc", {}, false, {}, "", ""});
    auto err = validate_manifest(m);
    EXPECT_TRUE(err.empty()) << err;
}

TEST(ValidateManifest, RefWithLineRangeIsValid) {
    ContextManifest m;
    m.refs.push_back({"", "", {1, 10}, true, {}, "", ""});
    auto err = validate_manifest(m);
    EXPECT_TRUE(err.empty()) << err;
}

TEST(ValidateManifest, EmptyRefIsInvalid) {
    ContextManifest m;
    m.refs.push_back({"", "", {}, false, {}, "", ""});
    auto err = validate_manifest(m);
    EXPECT_FALSE(err.empty());
}

// =============================================================================
// compute_manifest_stats tests
// =============================================================================

TEST(ManifestStats, ComputesCorrectly) {
    ContextManifest m;
    m.refs.push_back({"file1.go", "Func1", {1, 10}, true, {}, "", ""});
    m.refs.push_back({"file1.go", "Func2", {15, 20}, true, {}, "", ""});
    m.refs.push_back({"file2.go", "Func3", {}, false, {}, "", ""});

    auto stats = compute_manifest_stats(m);
    EXPECT_EQ(stats.ref_count, 3);
    EXPECT_EQ(stats.file_count, 2);
    EXPECT_EQ(stats.total_lines, 16);  // (10-1+1) + (20-15+1) = 10 + 6
}

// =============================================================================
// parse_expansion_directive tests
// =============================================================================

TEST(ParseExpansionDirective, SimpleDirective) {
    auto [type, depth] = parse_expansion_directive("callers");
    EXPECT_EQ(type, "callers");
    EXPECT_EQ(depth, 1);
}

TEST(ParseExpansionDirective, DirectiveWithDepth) {
    auto [type, depth] = parse_expansion_directive("callers:3");
    EXPECT_EQ(type, "callers");
    EXPECT_EQ(depth, 3);
}

TEST(ParseExpansionDirective, DirectiveWithInvalidDepth) {
    auto [type, depth] = parse_expansion_directive("callees:abc");
    EXPECT_EQ(type, "callees");
    EXPECT_EQ(depth, 1);
}

TEST(ParseExpansionDirective, DirectiveWithZeroDepth) {
    auto [type, depth] = parse_expansion_directive("tests:0");
    EXPECT_EQ(type, "tests");
    EXPECT_EQ(depth, 1);
}

// =============================================================================
// hydrated_context_to_json tests
// =============================================================================

TEST(HydratedContextJson, SerializesCorrectly) {
    HydratedContext ctx;
    ctx.task = "review";
    ctx.stats.refs_loaded = 2;
    ctx.stats.symbols_hydrated = 2;
    ctx.stats.tokens_approx = 500;

    HydratedRef r1;
    r1.file = "main.go";
    r1.symbol = "main";
    r1.lines = {1, 5};
    r1.source = "func main() {}";
    r1.symbol_type = "function";
    r1.is_exported = false;
    ctx.refs.push_back(std::move(r1));

    HydratedRef r2;
    r2.file = "api/handler.go";
    r2.symbol = "Handle";
    r2.lines = {10, 30};
    r2.source = "func Handle(w http.ResponseWriter) {}";
    r2.signature = "func Handle(w http.ResponseWriter)";
    r2.is_exported = true;
    ctx.refs.push_back(std::move(r2));

    ctx.warnings.push_back("some warning");

    auto j = hydrated_context_to_json(ctx);
    EXPECT_EQ(j["task"], "review");
    EXPECT_EQ(j["refs"].size(), 2u);
    EXPECT_EQ(j["refs"][0]["file"], "main.go");
    EXPECT_EQ(j["refs"][0]["symbol"], "main");
    EXPECT_EQ(j["refs"][0]["symbol_type"], "function");
    EXPECT_EQ(j["refs"][1]["is_exported"], true);
    EXPECT_EQ(j["refs"][1]["signature"],
              "func Handle(w http.ResponseWriter)");
    EXPECT_EQ(j["stats"]["refs_loaded"], 2);
    EXPECT_EQ(j["stats"]["tokens_approx"], 500);
    EXPECT_EQ(j["warnings"].size(), 1u);
}

// =============================================================================
// handle_context dispatch tests
// =============================================================================

class ContextHandlerFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_context_test_");
        std::filesystem::create_directories(temp_dir_);

        write_file(temp_dir_ / "main.go",
                   "package main\n\n"
                   "func main() {\n"
                   "\thandleRequest()\n"
                   "}\n");
        write_file(temp_dir_ / "handler.go",
                   "package main\n\n"
                   "func handleRequest() {\n"
                   "\tparseInput(\"hello\")\n"
                   "}\n");
        write_file(temp_dir_ / "utils.go",
                   "package main\n\n"
                   "func parseInput(s string) int {\n"
                   "\treturn len(s)\n"
                   "}\n");

        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());
    }

    void TearDown() override {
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
};

TEST_F(ContextHandlerFixture, InvalidOperationReturnsError) {
    nlohmann::json params = {{"operation", "delete"}};
    auto result =
        handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_TRUE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("error"));
}

TEST_F(ContextHandlerFixture, MissingOperationReturnsError) {
    nlohmann::json params = nlohmann::json::object();
    auto result =
        handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_TRUE(result.is_error);
}

TEST_F(ContextHandlerFixture, SaveToStringReturnsManifest) {
    nlohmann::json params = {
        {"operation", "save"},
        {"to_string", true},
        {"task", "test save"},
        {"refs",
         {{{"f", "main.go"}, {"s", "main"}, {"l", {{"start", 3}, {"end", 5}}}}}}};

    auto result =
        handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_FALSE(result.is_error) << result.text;

    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("manifest"));
    EXPECT_EQ(j["ref_count"], 1);
    EXPECT_EQ(j["file_count"], 1);
}

TEST_F(ContextHandlerFixture, SaveToFileAndLoadRoundTrip) {
    auto manifest_path = temp_dir_ / "test_manifest.json";

    // Save
    nlohmann::json save_params = {
        {"operation", "save"},
        {"to_file", "test_manifest.json"},
        {"task", "roundtrip test"},
        {"refs",
         {{{"f", "handler.go"},
           {"s", "handleRequest"},
           {"l", {{"start", 3}, {"end", 5}}}}}}};

    auto save_result =
        handle_context(save_params, *indexer_, temp_dir_.string());
    EXPECT_FALSE(save_result.is_error) << save_result.text;

    auto save_j = nlohmann::json::parse(save_result.text);
    EXPECT_EQ(save_j["saved"], "test_manifest.json");

    // Load
    nlohmann::json load_params = {{"operation", "load"},
                                  {"from_file", "test_manifest.json"}};

    auto load_result =
        handle_context(load_params, *indexer_, temp_dir_.string());
    EXPECT_FALSE(load_result.is_error) << load_result.text;

    auto load_j = nlohmann::json::parse(load_result.text);
    EXPECT_EQ(load_j["task"], "roundtrip test");
    EXPECT_TRUE(load_j.contains("refs"));
    EXPECT_GE(load_j["refs"].size(), 1u);
    EXPECT_EQ(load_j["stats"]["refs_loaded"], 1);
}

// Manifest text is caller/source-derived and may hold non-UTF-8 bytes (0x8A
// latin-1). The strict dump(2) used to throw type_error.316 and fail the
// whole save; both the to_file and to_string paths must serialize lossily.
TEST_F(ContextHandlerFixture, SaveToleratesInvalidUtf8InRefNote) {
    std::string bad_note = "latin1 \x8A byte";
    nlohmann::json params = {
        {"operation", "save"},
        {"to_string", true},
        {"task", "utf8"},
        {"refs", {{{"f", "main.go"}, {"s", "main"}, {"note", bad_note}}}}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_FALSE(result.is_error) << result.text;

    nlohmann::json file_params = {
        {"operation", "save"},
        {"to_file", "utf8_manifest.json"},
        {"task", "utf8"},
        {"refs", {{{"f", "main.go"}, {"s", "main"}, {"note", bad_note}}}}};
    auto file_result =
        handle_context(file_params, *indexer_, temp_dir_.string());
    EXPECT_FALSE(file_result.is_error) << file_result.text;
    EXPECT_TRUE(
        std::filesystem::exists(temp_dir_ / "utf8_manifest.json"));
}

// resolve_manifest_path must confine manifests to the project root: `..`
// traversal and out-of-root absolute paths are errors, never filesystem
// writes/reads outside the root.
TEST_F(ContextHandlerFixture, SaveRejectsPathEscapingProjectRoot) {
    for (const std::string& escape :
         {std::string("../escape.json"),
          std::string("sub/../../escape.json"),
          std::string("/tmp/lci_context_escape.json")}) {
        nlohmann::json params = {
            {"operation", "save"},
            {"to_file", escape},
            {"refs", {{{"f", "main.go"}, {"s", "main"}}}}};
        auto result =
            handle_context(params, *indexer_, temp_dir_.string());
        EXPECT_TRUE(result.is_error) << escape << ": " << result.text;
    }
    EXPECT_FALSE(std::filesystem::exists(temp_dir_.parent_path() /
                                         "escape.json"));
}

#ifndef _WIN32
// The save used to write `<to_file>.tmp` with a plain ofstream, which follows
// a symlink planted at that predictable name: any file the server user can
// write, inside or outside the root, was overwritten with manifest JSON.
TEST_F(ContextHandlerFixture, SaveNeverWritesThroughAPlantedTempSymlink) {
    namespace fs = std::filesystem;
    auto outside = temp_dir_.parent_path() /
                   (temp_dir_.filename().string() + "_victim.txt");
    write_file(outside, "VICTIM");
    fs::create_symlink(outside, temp_dir_ / "planted.json.tmp");

    nlohmann::json params = {
        {"operation", "save"},
        {"to_file", "planted.json"},
        {"refs", {{{"f", "main.go"}, {"s", "main"}}}}};
    auto r = handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_FALSE(r.is_error) << r.text;

    std::ifstream in(outside, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    EXPECT_EQ(content, "VICTIM") << "save wrote through the planted symlink";
    EXPECT_FALSE(fs::is_symlink(temp_dir_ / "planted.json"));
    std::error_code ec;
    fs::remove(outside, ec);
}
#endif

// A manifest save is a write tool confined to the root, but the root holds
// source and git state. Overwriting a file that is not a manifest, or any
// path under `.git`, turns a context save into arbitrary in-root file
// replacement (e.g. `.git/config` gains attacker-chosen JSON, or main.go is
// destroyed). Both must be refused with the target left byte-identical.
TEST_F(ContextHandlerFixture, SaveRefusesToReplaceANonManifestFile) {
    namespace fs = std::filesystem;
    std::ifstream before_in(temp_dir_ / "main.go", std::ios::binary);
    std::string before((std::istreambuf_iterator<char>(before_in)),
                       std::istreambuf_iterator<char>());
    ASSERT_FALSE(before.empty());

    nlohmann::json params = {
        {"operation", "save"},
        {"to_file", "main.go"},
        {"refs", {{{"f", "main.go"}, {"s", "main"}}}}};
    auto r = handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_TRUE(r.is_error) << r.text;

    std::ifstream after_in(temp_dir_ / "main.go", std::ios::binary);
    std::string after((std::istreambuf_iterator<char>(after_in)),
                      std::istreambuf_iterator<char>());
    EXPECT_EQ(after, before);
}

TEST_F(ContextHandlerFixture, SaveRefusesPathsUnderGitDirectory) {
    namespace fs = std::filesystem;
    for (const std::string& target :
         {std::string(".git/config"), std::string(".git/hooks/pre-commit"),
          std::string("sub/.git/new.json")}) {
        nlohmann::json params = {
            {"operation", "save"},
            {"to_file", target},
            {"refs", {{{"f", "main.go"}, {"s", "main"}}}}};
        auto r = handle_context(params, *indexer_, temp_dir_.string());
        EXPECT_TRUE(r.is_error) << target << ": " << r.text;
        EXPECT_FALSE(fs::exists(temp_dir_ / target)) << target;
    }
}

TEST_F(ContextHandlerFixture, LoadRejectsPathEscapingProjectRoot) {
    nlohmann::json params = {{"operation", "load"},
                             {"from_file", "../outside_manifest.json"}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_TRUE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("error"));
}

// An absolute path INSIDE the root stays accepted (pre-confinement behavior
// that legitimate callers rely on).
TEST_F(ContextHandlerFixture, SaveAcceptsAbsolutePathInsideRoot) {
    auto abs = (temp_dir_ / "abs_manifest.json").string();
    nlohmann::json params = {
        {"operation", "save"},
        {"to_file", abs},
        {"refs", {{{"f", "main.go"}, {"s", "main"}}}}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_FALSE(result.is_error) << result.text;
    EXPECT_TRUE(std::filesystem::exists(abs));
}

TEST_F(ContextHandlerFixture, LoadFromStringWorks) {
    nlohmann::json manifest = {
        {"task", "string load"},
        {"refs",
         {{{"f", "main.go"},
           {"s", "main"},
           {"l", {{"start", 3}, {"end", 5}}}}}}};

    nlohmann::json params = {{"operation", "load"},
                             {"from_string", manifest.dump()}};

    auto result =
        handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_FALSE(result.is_error) << result.text;

    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j["task"], "string load");
    EXPECT_EQ(j["stats"]["refs_loaded"], 1);
}

TEST_F(ContextHandlerFixture, SaveMissingRefsReturnsError) {
    nlohmann::json params = {{"operation", "save"}, {"to_string", true}};
    auto result =
        handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_TRUE(result.is_error);
}

TEST_F(ContextHandlerFixture, SaveMissingDestinationReturnsError) {
    nlohmann::json params = {
        {"operation", "save"},
        {"refs", {{{"f", "main.go"}, {"s", "main"}}}}};
    auto result =
        handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_TRUE(result.is_error);
}

TEST_F(ContextHandlerFixture, LoadMissingSourceReturnsError) {
    nlohmann::json params = {{"operation", "load"}};
    auto result =
        handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_TRUE(result.is_error);
}

TEST_F(ContextHandlerFixture, AppendModeAddsRefs) {
    auto manifest_path = temp_dir_ / "append_test.json";

    // First save
    nlohmann::json save1 = {
        {"operation", "save"},
        {"to_file", "append_test.json"},
        {"task", "append test"},
        {"refs", {{{"f", "main.go"}, {"s", "main"}}}}};
    auto r1 = handle_context(save1, *indexer_, temp_dir_.string());
    EXPECT_FALSE(r1.is_error) << r1.text;

    // Append
    nlohmann::json save2 = {
        {"operation", "save"},
        {"to_file", "append_test.json"},
        {"append", true},
        {"refs", {{{"f", "handler.go"}, {"s", "handleRequest"}}}}};
    auto r2 = handle_context(save2, *indexer_, temp_dir_.string());
    EXPECT_FALSE(r2.is_error) << r2.text;

    auto j2 = nlohmann::json::parse(r2.text);
    EXPECT_EQ(j2["ref_count"], 2);
}

// append=true used to swallow every load_manifest_from_file error (bad JSON,
// failed validation) and then OVERWRITE the manifest with just the new refs —
// a silent destroy-on-corrupt. A corrupt existing manifest must fail the call
// and leave the file byte-identical.
TEST_F(ContextHandlerFixture, AppendToCorruptManifestErrorsAndLeavesFile) {
    const std::string corrupt = "{ this is not json !!!";
    write_file(temp_dir_ / "corrupt.json", corrupt);

    nlohmann::json params = {
        {"operation", "save"},
        {"to_file", "corrupt.json"},
        {"append", true},
        {"refs", {{{"f", "main.go"}, {"s", "main"}}}}};
    auto r = handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_TRUE(r.is_error) << r.text;

    std::ifstream in(temp_dir_ / "corrupt.json", std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    EXPECT_EQ(content, corrupt) << "append must not overwrite a corrupt file";
}

// Appending an invalid ref must fail the whole save explicitly and leave the
// existing manifest byte-for-byte unchanged (the load path isolates invalid
// refs, but a save that persisted them would write an un-hydratable manifest).
// An invalid appended ref is any of: a verbose-only `{file, symbol}` ref, a
// bare `{}`, or a present-but-wrong-typed selector — each carries no honoured
// compact selector, so it is never a legitimate ref to store. A valid sibling
// in the same batch must not let the invalid one through, and none of the new
// refs may reach the file.
TEST_F(ContextHandlerFixture, AppendRejectsInvalidRefsAndLeavesFile) {
    const std::string manifest_name = "append_invalid.json";
    auto manifest_path = temp_dir_ / manifest_name;

    // Seed a valid one-ref manifest.
    nlohmann::json seed = {
        {"operation", "save"},
        {"to_file", manifest_name},
        {"task", "seed"},
        {"refs", {{{"f", "main.go"}, {"s", "main"}}}}};
    auto seeded = handle_context(seed, *indexer_, temp_dir_.string());
    ASSERT_FALSE(seeded.is_error) << seeded.text;

    std::ifstream before(manifest_path, std::ios::binary);
    const std::string original((std::istreambuf_iterator<char>(before)),
                               std::istreambuf_iterator<char>());
    ASSERT_FALSE(original.empty());

    // A well-formed sibling that would merge cleanly if it stood alone.
    const nlohmann::json valid = {{"f", "handler.go"}, {"s", "handleRequest"}};
    const std::vector<nlohmann::json> invalid = {
        nlohmann::json{{"file", "main.go"}, {"symbol", "main"}},  // verbose-only
        nlohmann::json::object(),                                  // bare {}
        nlohmann::json{{"f", 123}, {"s", "main"}},                 // wrong-typed
        nlohmann::json{{"f", "main.go"},
                       {"l", {{"s", "not-an-int"}}}},              // bad bound
    };

    for (size_t i = 0; i < invalid.size(); ++i) {
        nlohmann::json refs = nlohmann::json::array();
        refs.push_back(valid);
        refs.push_back(invalid[i]);
        nlohmann::json attempt = {
            {"operation", "save"},
            {"to_file", manifest_name},
            {"append", true},
            {"refs", refs}};
        auto r = handle_context(attempt, *indexer_, temp_dir_.string());
        EXPECT_TRUE(r.is_error)
            << "appending invalid ref #" << i << " must fail: " << r.text;

        std::ifstream after(manifest_path, std::ios::binary);
        const std::string now((std::istreambuf_iterator<char>(after)),
                              std::istreambuf_iterator<char>());
        EXPECT_EQ(now, original)
            << "appending invalid ref #" << i
            << " must leave the existing file byte-for-byte unchanged: "
            << now;
    }

    // The valid sibling did not sneak in either: the manifest still holds the
    // single seed ref.
    nlohmann::json load = {{"operation", "load"},
                           {"from_file", manifest_name}};
    auto loaded = handle_context(load, *indexer_, temp_dir_.string());
    ASSERT_FALSE(loaded.is_error) << loaded.text;
    auto lj = nlohmann::json::parse(loaded.text);
    EXPECT_EQ(lj.value("stats", nlohmann::json::object())
                  .value("refs_loaded", -1),
              1)
        << "a failed append must not add any ref to the manifest: "
        << loaded.text;
}

// Append-direction counterpart of AppendRejectsInvalidRefsAndLeavesFile: the
// invalid ref lives in the manifest ALREADY ON DISK, and every ref being
// appended is valid. The append-oriented loader silently dropped invalid_out,
// so the merge-and-overwrite erased the invalid existing ref from disk and
// reported success. A destination that cannot be round-tripped losslessly must
// refuse the append and leave its bytes untouched. Seeds are written directly
// with an ofstream: a save call rejects those refs and cannot produce the
// state under test.
TEST_F(ContextHandlerFixture,
       AppendToManifestWithInvalidExistingRefErrorsAndLeavesFile) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"verbose-only-second-ref",
         R"({"t":"seed","v":"1.0","r":[{"f":"main.go","s":"main"},)"
         R"({"file":"main.go","symbol":"main"}]})"},
        {"bare-object-second-ref",
         R"({"t":"seed","v":"1.0","r":[{"f":"main.go","s":"main"},{}]})"},
        {"wrong-typed-second-ref",
         R"({"t":"seed","v":"1.0","r":[{"f":"main.go","s":"main"},)"
         R"({"f":123,"s":"main"}]})"},
    };
    const std::string manifest_name = "append_invalid_existing.json";
    const auto manifest_path = temp_dir_ / manifest_name;
    for (const auto& [label, seed_json] : cases) {
        {
            std::ofstream out(manifest_path,
                              std::ios::binary | std::ios::trunc);
            out << seed_json;
        }
        std::ifstream before(manifest_path, std::ios::binary);
        const std::string original((std::istreambuf_iterator<char>(before)),
                                   std::istreambuf_iterator<char>());
        ASSERT_EQ(original, seed_json) << label;

        nlohmann::json attempt = {
            {"operation", "save"},
            {"to_file", manifest_name},
            {"append", true},
            {"refs", {{{"f", "handler.go"}, {"s", "handleRequest"}}}}};
        auto r = handle_context(attempt, *indexer_, temp_dir_.string());
        EXPECT_TRUE(r.is_error)
            << label << ": appending a valid ref to a manifest holding an "
                          "invalid existing ref must fail, got: "
            << r.text;
        EXPECT_NE(r.text.find("cannot append"), std::string::npos)
            << label << ": " << r.text;
        EXPECT_NE(r.text.find("unreadable"), std::string::npos)
            << label << ": " << r.text;

        std::ifstream after(manifest_path, std::ios::binary);
        const std::string now((std::istreambuf_iterator<char>(after)),
                              std::istreambuf_iterator<char>());
        EXPECT_EQ(now, original)
            << label << ": a refused append must leave the manifest bytes "
                          "unchanged: "
            << now;
    }
}

// Load guardrail over the same three seeded destinations: the invalid existing
// ref is isolated (reason == "invalid_ref"), the valid sibling still hydrates,
// no top-level error is returned. Fixing append must not regress this.
TEST_F(ContextHandlerFixture,
       LoadManifestWithInvalidExistingRefStillIsolatesAndHydrates) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"verbose-only-second-ref",
         R"({"t":"seed","v":"1.0","r":[{"f":"main.go","s":"main"},)"
         R"({"file":"main.go","symbol":"main"}]})"},
        {"bare-object-second-ref",
         R"({"t":"seed","v":"1.0","r":[{"f":"main.go","s":"main"},{}]})"},
        {"wrong-typed-second-ref",
         R"({"t":"seed","v":"1.0","r":[{"f":"main.go","s":"main"},)"
         R"({"f":123,"s":"main"}]})"},
    };
    const std::string manifest_name = "load_invalid_existing.json";
    const auto manifest_path = temp_dir_ / manifest_name;
    for (const auto& [label, seed_json] : cases) {
        {
            std::ofstream out(manifest_path,
                              std::ios::binary | std::ios::trunc);
            out << seed_json;
        }
        nlohmann::json params = {{"operation", "load"},
                                 {"from_file", manifest_name}};
        auto r = handle_context(params, *indexer_, temp_dir_.string());
        ASSERT_FALSE(r.is_error) << label << ": " << r.text;
        auto j = nlohmann::json::parse(r.text);
        EXPECT_EQ(j["stats"]["refs_loaded"], 1)
            << label << ": the valid sibling must hydrate: " << r.text;
        ASSERT_EQ(j["unresolved"].size(), 1u)
            << label << ": exactly one unresolved entry expected: " << r.text;
        EXPECT_EQ(j["unresolved"][0]["reason"], "invalid_ref")
            << label << ": " << r.text;
    }
}

// apply_expansions used to hydrate callers/callees and then discard them
// ((void)expanded), charging tokens for content that never reached the
// response. A 'callers' directive must surface the caller's source in the
// hydrated refs: main() calls handleRequest(), so expanding handleRequest
// must emit main.
TEST_F(ContextHandlerFixture, ExpansionCallersEmitContent) {
    nlohmann::json manifest = {
        {"refs",
         {{{"f", "handler.go"},
           {"s", "handleRequest"},
           {"x", nlohmann::json::array({"callers"})}}}}};
    nlohmann::json params = {{"operation", "load"},
                             {"from_string", manifest.dump()}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    ASSERT_FALSE(result.is_error) << result.text;

    auto j = nlohmann::json::parse(result.text);
    bool found_caller = false;
    for (const auto& r : j["refs"]) {
        if (r.value("symbol", "") == "main") found_caller = true;
    }
    EXPECT_TRUE(found_caller) << "callers expansion must emit content: "
                              << j.dump();
}

// =============================================================================
// Shared hydration budget (task 01M2VE7HFD8XREW9WGESXYCDAE)
//
// ONE budget is charged across the whole working set: the estimate is
// ceil(UTF-8 bytes of the FINAL serialized context JSON / 4) — an estimate of
// wire size, deliberately NOT a model-tokenizer count. The old loader charged
// only the source bytes of each ref (not the JSON envelope, stats, or warnings)
// and admitted a whole ref after checking only PRIOR usage, so the response
// silently overshot max_tokens and the first ref could be arbitrarily large.
// These tests assert the serialized size directly and pin the new contract:
// primaries admitted before expansions, dedup by canonical identity with role/
// relationship provenance retained (never repeated source), no oversized first
// ref/expansion, a typed budget_too_small when even the minimal envelope cannot
// fit, and independent traversal bounds (input refs, depth, visited targets).
// =============================================================================

// UTF-8 byte length of the emitted context JSON, as a token estimate: ceil/4.
static int serialized_estimate(const std::string& json_text) {
    return static_cast<int>((json_text.size() + 3) / 4);
}

class ContextBudgetFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_ctx_budget_");
        std::filesystem::create_directories(temp_dir_);

        // main(): small body, calls handleRequest.
        write_file(temp_dir_ / "main.go",
                   "package main\n\n"
                   "func main() {\n"
                   "\thandleRequest()\n"
                   "}\n");
        // handleRequest(): small body, calls parseInput.
        write_file(temp_dir_ / "handler.go",
                   "package main\n\n"
                   "func handleRequest() {\n"
                   "\tparseInput(\"hello\")\n"
                   "}\n");
        // parseInput(): deliberately large so a tight budget cannot admit its
        // full source alongside anything else.
        std::string big = "package main\n\nfunc parseInput(s string) int {\n";
        for (int i = 0; i < 120; ++i) {
            big += "\tlet x" + std::to_string(i) + " = " + std::to_string(i) +
                   " // a filler line to inflate the body\n";
        }
        big += "\treturn len(s)\n}\n";
        write_file(temp_dir_ / "utils.go", big);

        // A call cycle: ping->pong->ping. callers:N must terminate and be
        // bounded by the shared traversal depth/visited caps.
        write_file(temp_dir_ / "cycle.go",
                   "package p\n\n"
                   "func ping() int { return pong() }\n\n"
                   "func pong() int { return ping() }\n");

        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());
    }
    void TearDown() override {
        indexer_.reset();
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }
    static void write_file(const std::filesystem::path& path,
                           const std::string& content) {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path);
        out << content;
        out.flush();
    }
    nlohmann::json load_manifest(nlohmann::json manifest, int max_tokens) {
        nlohmann::json params = {{"operation", "load"},
                                 {"from_string", manifest.dump()},
                                 {"max_tokens", max_tokens}};
        auto result = handle_context(params, *indexer_, temp_dir_.string());
        if (result.is_error) {
            return nlohmann::json{{"__error__", result.text}};
        }
        return nlohmann::json::parse(result.text);
    }
    ToolResult load_raw(nlohmann::json manifest, int max_tokens) {
        nlohmann::json params = {{"operation", "load"},
                                 {"from_string", manifest.dump()},
                                 {"max_tokens", max_tokens}};
        return handle_context(params, *indexer_, temp_dir_.string());
    }
    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
};

// max_tokens <= 0 keeps the legacy unlimited path: every ref hydrates, no
// truncation, no budget error.
TEST_F(ContextBudgetFixture, ZeroBudgetPreservesLegacyUnlimitedHydration) {
    nlohmann::json manifest = {
        {"r", {{{"f", "main.go"}, {"s", "main"}},
               {{"f", "handler.go"}, {"s", "handleRequest"}},
               {{"f", "utils.go"}, {"s", "parseInput"}}}}};
    nlohmann::json params = {{"operation", "load"},
                             {"from_string", manifest.dump()}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j["stats"]["refs_loaded"], 3) << j.dump();
    EXPECT_FALSE(j["stats"]["truncated"].get<bool>()) << j.dump();
}

// A budget so small the empty response envelope cannot fit is a typed
// budget_too_small error, never a truncated-but-valid partial payload and
// never a negative budget.
TEST_F(ContextBudgetFixture, BudgetTooSmallIsTypedError) {
    nlohmann::json manifest = {
        {"r", {{{"f", "main.go"}, {"s", "main"}}}}};
    auto r = load_raw(manifest, 1);
    ASSERT_TRUE(r.is_error) << "expected an error for an unfillable envelope: "
                            << r.text;
    auto j = nlohmann::json::parse(r.text);
    EXPECT_EQ(j.value("code", ""), "budget_too_small") << r.text;
    // It is a machine-readable code, not only prose.
    EXPECT_TRUE(j.contains("error")) << r.text;
}

// The first ref (primary) is never admitted if its serialized contribution
// cannot fit: the loader returns valid JSON with zero refs, truncation and an
// omitted count, and never leaks the oversized body clipped as if complete.
TEST_F(ContextBudgetFixture, NeverAdmitsOversizedFirstRef) {
    // utils.go/parseInput has a deliberately large body. Choose a budget that
    // fits the empty reporting envelope but not the large body.
    nlohmann::json manifest = {
        {"r", {{{"f", "utils.go"}, {"s", "parseInput"}}}}};
    // Confirm the minimal envelope fits at this budget while the ref does not,
    // by first checking a smaller budget is a budget_too_small error.
    auto too_small = load_raw(manifest, 40);
    ASSERT_TRUE(too_small.is_error) << too_small.text;
    auto too_small_j = nlohmann::json::parse(too_small.text);
    EXPECT_EQ(too_small_j.value("code", ""), "budget_too_small");

    // 150 tokens (600 bytes) fits the envelope but not the ~6KB body, so the
    // oversized first ref is omitted, never admitted or clipped.
    auto j = load_manifest(manifest, 150);
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_TRUE(j["stats"]["truncated"].get<bool>()) << j.dump();
    EXPECT_EQ(j["stats"]["refs_loaded"], 0) << j.dump();
    EXPECT_GE(j["stats"]["refs_omitted"], 1) << j.dump();
    // The oversized source must not be present (not clipped, not admitted).
    auto dumped = j.dump();
    EXPECT_EQ(dumped.find("a filler line to inflate"), std::string::npos)
        << "oversized ref must not leak (even clipped): " << dumped;
}

// For every positive budget, the FINAL serialized JSON's ceil(bytes/4) estimate
// never exceeds max_tokens — the invariant the old byte-of-source accounting
// broke (the JSON envelope + stats + warnings add bytes on top of sources).
TEST_F(ContextBudgetFixture, SerializedSizeNeverExceedsBudget) {
    nlohmann::json manifest = {
        {"t", "working set"},
        {"r", {{{"f", "main.go"}, {"s", "main"}, {"role", "primary"}},
               {{"f", "handler.go"},
                {"s", "handleRequest"},
                {"role", "contract"},
                {"x", nlohmann::json::array({"callers", "callees"})}},
               {{"f", "utils.go"}, {"s", "parseInput"}, {"role", "modify"}}}}};
    for (int budget : {120, 200, 300, 500, 800, 1200, 2000, 8000}) {
        auto j = load_manifest(manifest, budget);
        if (j.contains("__error__")) {
            // budget_too_small is allowed only below the minimal envelope.
            auto e = nlohmann::json::parse(j["__error__"].get<std::string>());
            EXPECT_EQ(e.value("code", ""), "budget_too_small")
                << "budget=" << budget << " " << j.dump();
            continue;
        }
        nlohmann::json params = {{"operation", "load"},
                                 {"from_string", manifest.dump()},
                                 {"max_tokens", budget}};
        auto result =
            handle_context(params, *indexer_, temp_dir_.string());
        ASSERT_FALSE(result.is_error);
        int est = serialized_estimate(result.text);
        EXPECT_LE(est, budget)
            << "budget=" << budget << " serialized estimate " << est
            << " exceeds the ceiling; bytes=" << result.text.size()
            << "\n" << result.text;
    }
}

// Multi-byte UTF-8 in a ref note is charged by its BYTE length, not its code
// point count. A note of all-ASCII would under-count the budget; the estimate
// must reflect the serialized UTF-8 bytes.
TEST_F(ContextBudgetFixture, NonAsciiIsChargedAsUtf8Bytes) {
    // "中" is 3 UTF-8 bytes; repeat to force a measurable byte-vs-codepoint gap.
    std::string note;
    for (int i = 0; i < 60; ++i) note += "中文漢字";  // 4*3 bytes each = 12B
    nlohmann::json manifest = {
        {"r", {{{"f", "main.go"}, {"s", "main"}, {"n", note}}}}};
    // Compute the full serialized size (unlimited) to pick a boundary budget.
    nlohmann::json unlimited = {{"operation", "load"},
                                {"from_string", manifest.dump()}};
    auto full = handle_context(unlimited, *indexer_, temp_dir_.string());
    ASSERT_FALSE(full.is_error) << full.text;
    int full_est = serialized_estimate(full.text);
    // The byte-based estimate must exceed a naive code-point count: this note
    // is 240 code points but 720 bytes, so the response is > 180 tokens by the
    // byte model.
    EXPECT_GT(full_est, 180)
        << "multi-byte note must inflate the byte-based estimate: "
        << full.text;
    // Charging exactly at the byte model: budget == full_est admits the whole
    // response (fits); budget == full_est - 1 (at least the envelope) either
    // omits the ref or is budget_too_small, but NEVER emits the oversized body.
    auto fits = load_manifest(manifest, full_est);
    ASSERT_FALSE(fits.contains("__error__")) << fits.dump();
    EXPECT_EQ(fits["stats"]["refs_loaded"], 1) << fits.dump();
    EXPECT_EQ(fits["stats"]["refs_omitted"], 0) << fits.dump();
    auto tight = load_manifest(manifest, 45);  // envelope fits, note body does not
    if (!tight.contains("__error__")) {
        EXPECT_EQ(tight["stats"]["refs_loaded"], 0) << tight.dump();
        EXPECT_TRUE(tight["stats"]["truncated"].get<bool>()) << tight.dump();
    }
}

// Bisection proves the boundary exactly: the smallest max_tokens that returns
// a non-error response yields a serialized estimate at or below that value,
// and one less than that boundary is budget_too_small (or omits content).
TEST_F(ContextBudgetFixture, ExactBoundaryNeverExceeds) {
    nlohmann::json manifest = {
        {"t", "bisect"},
        {"r", {{{"f", "main.go"}, {"s", "main"}, {"role", "primary"}}}}};
    int lo = 1, hi = 8000;
    // Find the minimal non-error budget in [1, 8000].
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        auto r = load_raw(manifest, mid);
        if (r.is_error) {
            auto j = nlohmann::json::parse(r.text);
            ASSERT_EQ(j.value("code", ""), "budget_too_small") << r.text;
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    auto result = load_raw(manifest, lo);
    ASSERT_FALSE(result.is_error) << "boundary budget must not error: "
                                  << result.text;
    int est = serialized_estimate(result.text);
    EXPECT_LE(est, lo) << "boundary response estimate " << est
                      << " exceeds its budget " << lo;
}

// Two primary refs naming the SAME resolved identity hydrate once; the second
// adds only its role to the first's provenance, and the source body is present
// exactly once (never repeated).
TEST_F(ContextBudgetFixture, DuplicatePrimariesDedupAndRetainProvenance) {
    nlohmann::json manifest = {
        {"r", {{{"f", "main.go"}, {"s", "main"}, {"role", "primary"}},
               {{"f", "main.go"}, {"s", "main"}, {"role", "boundary"}}}}};
    auto j = load_manifest(manifest, 8000);
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    ASSERT_EQ(j["refs"].size(), 1u)
        << "same file+symbol must hydrate once: " << j.dump();
    const auto& r = j["refs"][0];
    // Both requested roles survive without repeating the source.
    ASSERT_TRUE(r.contains("provenance")) << r.dump();
    auto dumped = r["provenance"].dump();
    EXPECT_NE(dumped.find("primary"), std::string::npos) << dumped;
    EXPECT_NE(dumped.find("boundary"), std::string::npos) << dumped;
    // The single emitted source is present exactly once across the whole
    // response: dedup collapsed both primaries onto one hydrated body.
    std::string body = r["source"].get<std::string>();
    EXPECT_NE(body.find("handleRequest()"), std::string::npos) << body;
    std::string full = j.dump();
    size_t first = full.find("handleRequest()");
    ASSERT_NE(first, std::string::npos) << full;
    EXPECT_EQ(full.find("handleRequest()", first + 1), std::string::npos)
        << "the source must be emitted once, not repeated by the duplicate: "
        << full;
}

// An expansion target that resolves to an identity already admitted as a
// primary is not repeated: its source appears once, and the relationship
// (e.g. "caller") is recorded as provenance on the surviving entry.
TEST_F(ContextBudgetFixture, ExpansionDedupsAgainstPrimaryWithProvenance) {
    // main is both a primary AND the caller of handleRequest.
    nlohmann::json manifest = {
        {"r", {{{"f", "main.go"}, {"s", "main"}, {"role", "primary"}},
               {{"f", "handler.go"},
                {"s", "handleRequest"},
                {"x", nlohmann::json::array({"callers"})}}}}};
    auto j = load_manifest(manifest, 8000);
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    int main_entries = 0;
    nlohmann::json main_ref;
    for (const auto& r : j["refs"]) {
        if (r.value("symbol", "") == "main") {
            ++main_entries;
            main_ref = r;
        }
    }
    EXPECT_EQ(main_entries, 1)
        << "main must appear once (primary), not repeated by the callers "
           "expansion: " << j.dump();
    auto prov = main_ref.value("provenance", nlohmann::json::array()).dump();
    EXPECT_NE(prov.find("caller"), std::string::npos)
        << "the relationship provenance must survive dedup: " << prov;
}

// Primaries are admitted before expansions: with a budget that fits the primary
// but not its expansion, the primary's source is present and the expansion is
// reported as omitted — never admitted out of priority order.
TEST_F(ContextBudgetFixture, PrimaryPriorityExpandsOnlyWithinBudget) {
    // parseInput is large; handleRequest is small and callees -> parseInput.
    nlohmann::json manifest = {
        {"r", {{{"f", "handler.go"},
                {"s", "handleRequest"},
                {"x", nlohmann::json::array({"callees"})}}}}};
    // Generous: both primary and callee admitted.
    auto roomy = load_manifest(manifest, 8000);
    ASSERT_FALSE(roomy.contains("__error__")) << roomy.dump();
    bool callee_present = false;
    for (const auto& r : roomy["refs"]) {
        if (r.value("symbol", "") == "parseInput") callee_present = true;
    }
    EXPECT_TRUE(callee_present) << roomy.dump();
    EXPECT_GT(roomy["stats"]["expansions_applied"], 0) << roomy.dump();
    // Priority invariant across budgets: whenever a callee expansion IS present,
    // its primary must be present too (never an expansion admitted ahead of its
    // primary); and the serialized estimate never exceeds the budget.
    for (int budget : {120, 200, 300, 500, 1000, 2000}) {
        auto r = load_raw(manifest, budget);
        if (r.is_error) continue;  // budget_too_small below the frame: allowed
        auto j = nlohmann::json::parse(r.text);
        int est = serialized_estimate(r.text);
        EXPECT_LE(est, budget) << "budget=" << budget << " est=" << est;
        bool primary_present = false, expansion_present = false;
        for (const auto& rr : j["refs"]) {
            if (rr.value("symbol", "") == "handleRequest") primary_present = true;
            if (rr.value("symbol", "") == "parseInput")
                expansion_present = true;
        }
        EXPECT_TRUE(primary_present || !expansion_present)
            << "an expansion must never be admitted ahead of its primary "
               "(budget=" << budget << "): " << j.dump();
    }
    // A budget that fits the primary but not the large callee expansion:
    // primary present, callee omitted, truncated reported.
    auto clipped = load_manifest(manifest, 250);
    if (!clipped.contains("__error__")) {
        bool p = false, e = false;
        for (const auto& rr : clipped["refs"]) {
            if (rr.value("symbol", "") == "handleRequest") p = true;
            if (rr.value("symbol", "") == "parseInput") e = true;
        }
        EXPECT_TRUE(p) << "primary fits at 250 and must be present: "
                       << clipped.dump();
        EXPECT_FALSE(e) << "the oversized callee expansion must be omitted: "
                        << clipped.dump();
    }
}

// A cyclic, over-deep callers expansion is bounded independently of the token
// budget: it terminates, and reports traversal truncation.
TEST_F(ContextBudgetFixture, CyclicDeepExpansionIsBounded) {
    nlohmann::json manifest = {
        {"r", {{{"f", "cycle.go"},
                {"s", "ping"},
                {"x", nlohmann::json::array({"callers:9"})}}}}};
    nlohmann::json params = {{"operation", "load"},
                             {"from_string", manifest.dump()},
                             {"max_tokens", 8000}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    // Bounded traversal is surfaced, not silently swallowed. The key is
    // always emitted, so assert its value, not its presence.
    EXPECT_TRUE(j["stats"].value("traversal_truncated", false))
        << "traversal truncation must be reported: " << j.dump();
    // Terminated (we are here) and every emitted ref is a distinct identity.
    absl::flat_hash_set<std::string> seen;
    for (const auto& r : j["refs"]) {
        std::string key = r.value("file", "") + "\x1f" + r.value("symbol", "") +
                          "\x1f" +
                          std::to_string(r.value("lines", nlohmann::json::object())
                                             .value("start", 0));
        EXPECT_TRUE(seen.insert(key).second)
            << "no identity may be emitted twice: " << j.dump();
    }
}

// The traversal caps bound the graph walk, not the token budget, so they hold
// for the default unbounded load too. Pre-fix they applied only when
// max_tokens > 0: a manifest loaded with the default (max_tokens omitted) and
// `callers:1000000` walked the whole caller closure, hydrating source for
// every symbol in it.
TEST_F(ContextBudgetFixture, UnboundedLoadStillClampsTraversalDepth) {
    nlohmann::json manifest = {
        {"r", {{{"f", "cycle.go"},
                {"s", "ping"},
                {"x", nlohmann::json::array({"callers:1000000"})}}}}};
    nlohmann::json params = {{"operation", "load"},
                             {"from_string", manifest.dump()}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j["stats"].value("traversal_truncated", false))
        << "an over-deep directive must be clamped and reported on an "
           "unbounded load: " << j.dump();
}

// The visited cap bounds the caller WALK, not only what is hydrated after it.
// Pre-fix expand_callers collected the whole depth-bounded closure (and fetched
// the last level's callers into a vector nobody read) before hydrate_symbol_ids
// applied visited_cap, so a symbol with many callers cost a walk over all of
// them for a capped handful of results.
TEST(ContextExpansionWalk, VisitedCapBoundsTheCallerWalk) {
    const auto dir = lci::test::unique_temp_dir("lci_ctx_walk_");
    std::filesystem::create_directories(dir);
    {
        std::ofstream out(dir / "walk.go");
        out << "package main\n\nfunc target() {}\n";
        for (int i = 0; i < 40; ++i) {
            out << "\nfunc c" << i << "() {\n\ttarget()\n}\n";
        }
    }
    Config config;
    config.project.root = dir.string();
    MasterIndex index(config);
    index.index_directory(dir.string());

    ExpansionEngine engine(index);
    ContextRef ref;
    ref.file = "walk.go";
    ref.symbol = "target";
    ref.expansions = {"callers:2"};
    auto primary = engine.hydrate_reference(ref, FormatType::Full, dir.string());
    ASSERT_TRUE(primary.error.empty()) << primary.error;

    absl::flat_hash_set<std::string> emitted;
    emitted.insert(engine.identity_key(primary.ref, dir.string()));
    ExpansionTally tally;
    tally.emitted_keys = &emitted;
    tally.max_depth = kHydrationMaxExpansionDepth;
    tally.visited_cap = 5;
    auto result = engine.apply_expansions(ref, primary.ref, FormatType::Full,
                                          dir.string(), tally);

    EXPECT_EQ(result.expanded.size(), 5u);
    EXPECT_TRUE(tally.traversal_truncated);
    EXPECT_LE(tally.walked, tally.visited_cap + 1)
        << "the walk reached " << tally.walked << " of 40 callers for a cap of "
        << tally.visited_cap;

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// Excess request inputs are rejected for a bounded load rather than silently
// traversed: more than the documented input-ref cap returns a typed error.
TEST_F(ContextBudgetFixture, ExcessInputRefsAreRejected) {
    nlohmann::json refs = nlohmann::json::array();
    for (int i = 0; i < 200; ++i) {
        refs.push_back(nlohmann::json{{"f", "main.go"}, {"s", "main"}});
    }
    nlohmann::json manifest = {{"r", refs}};
    auto result = load_raw(manifest, 8000);
    ASSERT_TRUE(result.is_error)
        << "a bounded load must reject more than the input-ref cap: "
        << result.text;
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j.value("code", ""), "too_many_refs") << result.text;
}

// The old loader checked the budget only before hydrating the NEXT ref, so the
// last admitted ref overshot and the remaining budget went negative into
// apply_expansions. Replaced assertion: with a budget below the first ref's
// serialized contribution, nothing is admitted and the response is still
// valid, non-negative, and honest about what was omitted.
TEST_F(ContextHandlerFixture, TokenBudgetTruncatesAndNeverGoesNegative) {
    nlohmann::json manifest = {
        {"refs",
         {{{"f", "main.go"},
           {"s", "main"},
           {"x", nlohmann::json::array({"callers"})}},
          {{"f", "handler.go"}, {"s", "handleRequest"}}}}};
    nlohmann::json params = {{"operation", "load"},
                             {"from_string", manifest.dump()},
                             {"max_tokens", 1}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    // A budget of 1 token cannot fit even the empty envelope: the contract now
    // fails explicitly rather than admitting an oversized first ref.
    ASSERT_TRUE(result.is_error)
        << "the old first-ref overshoot is replaced by an explicit small-budget "
           "rejection: " << result.text;
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j.value("code", ""), "budget_too_small") << result.text;
}

// =============================================================================
// ExpansionEngine tests
// =============================================================================

TEST_F(ContextHandlerFixture, HydrateReferenceByLineRange) {
    ExpansionEngine engine(*indexer_);

    ContextRef ref;
    ref.file = "main.go";
    ref.line_range = {3, 5};
    ref.has_line_range = true;

    auto result =
        engine.hydrate_reference(ref, FormatType::Full, temp_dir_.string());
    EXPECT_TRUE(result.error.empty()) << result.error;
    EXPECT_FALSE(result.ref.source.empty());
    EXPECT_GT(result.tokens, 0);
}

TEST_F(ContextHandlerFixture, HydrateReferenceBySymbol) {
    ExpansionEngine engine(*indexer_);

    ContextRef ref;
    ref.file = "main.go";
    ref.symbol = "main";

    auto result =
        engine.hydrate_reference(ref, FormatType::Full, temp_dir_.string());
    // May or may not find symbol depending on index state
    // Either succeeds or gives a clear error
    if (result.error.empty()) {
        EXPECT_FALSE(result.ref.source.empty());
    }
}

// A file-only ref (a file with no symbol and no line range) under the default
// Full format hydrates to the file's own symbol outline — the honest answer to
// "what is in this file" when nothing more specific was selected. It used to be
// rejected as invalid_ref, which made a mixed working set (some targeted
// symbols, some whole files) impossible to hydrate in one load.
TEST_F(ContextHandlerFixture, HydrateReferenceFileOnlyReturnsOutline) {
    ExpansionEngine engine(*indexer_);

    ContextRef ref;
    ref.file = "handler.go";

    auto result =
        engine.hydrate_reference(ref, FormatType::Full, temp_dir_.string());
    ASSERT_TRUE(result.error.empty()) << result.error;
    EXPECT_EQ(result.reason, RefResolution::Resolved);
    // Outline lists the file's own symbols by name and kind, never the body.
    EXPECT_NE(result.ref.source.find("handleRequest"), std::string::npos)
        << result.ref.source;
    EXPECT_EQ(result.ref.source.find("parseInput(\"hello\")"),
              std::string::npos)
        << "an outline must not copy the function body: " << result.ref.source;
}

// Finding 3: format=signatures/outline were parsed but silently ignored
// (context_manifest_expander.cpp always returned the full body regardless
// of `format`). Implemented: signatures returns just the declaration line,
// outline lists the file's own symbols instead of any one symbol's body.
TEST_F(ContextHandlerFixture, HydrateReferenceSignaturesFormatReturnsOneLine) {
    ExpansionEngine engine(*indexer_);

    ContextRef ref;
    ref.file = "utils.go";
    ref.symbol = "parseInput";

    auto result = engine.hydrate_reference(ref, FormatType::Signatures,
                                           temp_dir_.string());
    ASSERT_TRUE(result.error.empty()) << result.error;
    EXPECT_EQ(result.ref.source.find('\n'), std::string::npos)
        << "signatures format must not include the function body: "
        << result.ref.source;
    EXPECT_NE(result.ref.source.find("parseInput"), std::string::npos)
        << result.ref.source;
    EXPECT_EQ(result.ref.source.find("return"), std::string::npos)
        << "body statement leaked into signatures output: "
        << result.ref.source;
}

TEST_F(ContextHandlerFixture, HydrateReferenceOutlineFormatListsFileSymbols) {
    ExpansionEngine engine(*indexer_);

    ContextRef ref;
    ref.file = "handler.go";

    auto result = engine.hydrate_reference(ref, FormatType::Outline,
                                           temp_dir_.string());
    ASSERT_TRUE(result.error.empty()) << result.error;
    EXPECT_NE(result.ref.source.find("handleRequest"), std::string::npos)
        << result.ref.source;
    // Outline is a listing, never the function's own body statement.
    EXPECT_EQ(result.ref.source.find("parseInput(\"hello\")"),
             std::string::npos)
        << result.ref.source;
}

// =============================================================================
// Identity resolution of saved references (task 01M2VE7HE4R66ZFB007ZHP1SYW)
//
// A saved file+symbol must resolve INSIDE that named file on every load. A
// stale line hint must never take precedence over the symbol identity, a
// same-name symbol in another file must never be substituted, and a
// same-file overload set must be reported as ambiguous rather than silently
// picking the first entry. Unresolved refs surface as structured entries
// carrying the original selector + role + a reason, while well-formed-but-
// unmatched input still keeps the successful refs.
// =============================================================================

class ContextResolutionFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_ctx_resolve_");
        std::filesystem::create_directories(temp_dir_);

        // Dup() is defined in two files with distinguishable bodies.
        write_file(temp_dir_ / "dup_a.go",
                   "package p\n"
                   "\n"
                   "func Dup() int { return 1 }\n");
        write_file(temp_dir_ / "dup_b.go",
                   "package p\n"
                   "\n"
                   "func Dup() int { return 2 }\n");
        // ghost.go is indexed but has NO Dup — a ref to ghost.go/Dup must
        // NOT borrow the other files' Dup source.
        write_file(temp_dir_ / "ghost.go",
                   "package p\n"
                   "\n"
                   "func GhostOnly() int { return 7 }\n");
        // Two same-file overloads: ambiguous by name.
        write_file(temp_dir_ / "over.cpp",
                   "int compute(int a) { return a; }\n"
                   "int compute(int a, int b) { return a + b; }\n");
        // Target() now lives on line 5; a stale hint at lines 1-2 would
        // return the unrelated package header.
        write_file(temp_dir_ / "shift.go",
                   "package p\n"
                   "\n"
                   "func Filler() int { return 0 }\n"
                   "\n"
                   "func Target() int { return 99 }\n");

        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());
    }

    void TearDown() override {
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

    nlohmann::json load(nlohmann::json manifest) {
        nlohmann::json params = {{"operation", "load"},
                                 {"from_string", manifest.dump()}};
        auto result = handle_context(params, *indexer_, temp_dir_.string());
        if (result.is_error) {
            return nlohmann::json{{"__error__", result.text}};
        }
        return nlohmann::json::parse(result.text);
    }

    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
};

TEST_F(ContextResolutionFixture, LoadMarksTheCodeThatChangedSinceTheSave) {
    nlohmann::json save = {
        {"operation", "save"},
        {"to_string", true},
        {"refs",
         {{{"f", "dup_a.go"}, {"s", "Dup"}},
          {{"f", "shift.go"}, {"s", "Target"}},
          {{"f", "dup_b.go"}, {"l", {{"s", 3}, {"e", 3}}}},
          {{"f", "ghost.go"}},
          {{"f", "ghost.go"}, {"s", "NotYet"}}}}};
    const auto saved = handle_context(save, *indexer_, temp_dir_.string());
    ASSERT_FALSE(saved.is_error) << saved.text;
    const auto manifest = nlohmann::json::parse(
        nlohmann::json::parse(saved.text)["manifest"].get<std::string>());
    EXPECT_EQ(manifest["r"][0]["h"].get<std::string>().size(), 16u);
    EXPECT_FALSE(manifest["r"][3].contains("h")) << "a whole file";
    EXPECT_FALSE(manifest["r"][4].contains("h")) << "a name without code";

    const auto unchanged = load(manifest);
    EXPECT_EQ(unchanged["refs"].size(), 4u) << unchanged;
    for (const auto& ref : unchanged["refs"]) {
        EXPECT_FALSE(ref.contains("changed")) << ref;
    }

    // Another body; the same body further down; another line in the range.
    const auto update = [&](const char* name, const std::string& text) {
        write_file(temp_dir_ / name, text);
        FileChangeBatch batch;
        batch.indexed.push_back((temp_dir_ / name).generic_string());
        ASSERT_EQ(indexer_->apply_file_changes(batch), 1u);
    };
    std::ifstream in(temp_dir_ / "shift.go");
    std::string shift{std::istreambuf_iterator<char>(in), {}};
    in.close();
    shift.insert(shift.find('\n') + 1, "\n// moved down\n\n");
    update("dup_a.go", "package p\n\nfunc Dup() int { return 100 }\n");
    update("shift.go", shift);
    update("dup_b.go", "package p\n\n// Dup is two.\nfunc Dup() int { return 2 }\n");

    for (const char* format : {"full", "signatures", "outline"}) {
        const auto result = handle_context({{"operation", "load"},
                                            {"format", format},
                                            {"from_string", manifest.dump()}},
                                           *indexer_, temp_dir_.string());
        const auto refs = nlohmann::json::parse(result.text)["refs"];
        ASSERT_EQ(refs.size(), 4u) << refs;
        EXPECT_EQ(refs[0].value("changed", false), true) << refs[0];
        EXPECT_FALSE(refs[1].contains("changed")) << refs[1];
        EXPECT_EQ(refs[2].value("changed", false), true) << refs[2];
        EXPECT_FALSE(refs[3].contains("changed")) << refs[3];
    }
}

TEST_F(ContextResolutionFixture, HashOfTheWrongTypeIsAnInvalidRef) {
    const auto j = load({{"r", {{{"f", "dup_a.go"}, {"s", "Dup"}, {"h", 7}}}}});
    EXPECT_EQ(j["refs"].size(), 0u) << j;
    ASSERT_EQ(j["unresolved"].size(), 1u) << j;
    EXPECT_EQ(j["unresolved"][0]["reason"], "invalid_ref");
}

// A ref naming a file that does not contain the symbol must NOT substitute a
// same-name symbol from another file: it is unresolved with reason
// missing_symbol, and no other file's source leaks into the response.
TEST_F(ContextResolutionFixture, MissingSymbolInNamedFileIsNotSubstituted) {
    auto j = load({{"r", {{{"f", "ghost.go"}, {"s", "Dup"}, {"role", "contract"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["refs"].size(), 0u)
        << "ghost.go has no Dup; the other files' Dup must not be borrowed: "
        << j.dump();
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["file"], "ghost.go");
    EXPECT_EQ(j["unresolved"][0]["symbol"], "Dup");
    EXPECT_EQ(j["unresolved"][0]["role"], "contract");
    EXPECT_EQ(j["unresolved"][0]["reason"], "missing_symbol");
    // The substituted bodies from dup_a/dup_b must not appear anywhere.
    auto dumped = j.dump();
    EXPECT_EQ(dumped.find("return 1"), std::string::npos);
    EXPECT_EQ(dumped.find("return 2"), std::string::npos);
}

// A ref to a file that is not in the index at all: missing_file.
TEST_F(ContextResolutionFixture, MissingFileIsReportedNotSubstituted) {
    auto j = load({{"r", {{{"f", "gone.go"}, {"s", "Dup"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["refs"].size(), 0u) << j.dump();
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["file"], "gone.go");
    EXPECT_EQ(j["unresolved"][0]["symbol"], "Dup");
    EXPECT_EQ(j["unresolved"][0]["reason"], "missing_file");
    auto dumped = j.dump();
    EXPECT_EQ(dumped.find("return 1"), std::string::npos);
    EXPECT_EQ(dumped.find("return 2"), std::string::npos);
}

// A same-name overload set inside one file must be reported ambiguous; the
// engine must not silently return the first candidate.
TEST_F(ContextResolutionFixture, OverloadedSymbolIsAmbiguousNotFirstMatch) {
    auto j = load({{"r", {{{"f", "over.cpp"}, {"s", "compute"}, {"role", "pattern"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["refs"].size(), 0u)
        << "compute is overloaded in over.cpp; picking either is a guess: "
        << j.dump();
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "ambiguous_symbol");
    EXPECT_EQ(j["unresolved"][0]["file"], "over.cpp");
    EXPECT_EQ(j["unresolved"][0]["role"], "pattern");
}

// A symbol ref with a stale line hint resolves by name (identity), ignoring
// the hint; the returned source/lines are the symbol's current position.
TEST_F(ContextResolutionFixture, StaleLineHintIsIgnoredForSymbolRef) {
    auto j = load({{"r",
                    {{{"f", "shift.go"},
                      {"s", "Target"},
                      {"l", {{"s", 1}, {"e", 2}}}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["unresolved"].size(), 0u) << j.dump();
    ASSERT_EQ(j["refs"].size(), 1u) << j.dump();
    const auto& r = j["refs"][0];
    EXPECT_EQ(r["file"], "shift.go");
    EXPECT_NE(r["source"].get<std::string>().find("return 99"), std::string::npos)
        << "must resolve Target's current body, not the stale lines 1-2: "
        << r.dump();
    EXPECT_EQ(r["source"].get<std::string>().find("package"),
              std::string::npos)
        << "stale hint leaked the file header: " << r.dump();
    EXPECT_EQ(r["lines"]["start"], 5) << r.dump();
}

// A pure line-range ref (no symbol) keeps literal current-index line
// semantics and identifies that limitation, but still hydrates.
TEST_F(ContextResolutionFixture, PureLineRangeRefIsFlaggedLiteral) {
    auto j = load({{"r", {{{"f", "shift.go"}, {"l", {{"s", 3}, {"e", 3}}}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["unresolved"].size(), 0u) << j.dump();
    ASSERT_EQ(j["refs"].size(), 1u) << j.dump();
    EXPECT_TRUE(j["refs"][0].contains("line_range_literal")) << j.dump();
    EXPECT_EQ(j["refs"][0]["line_range_literal"], true) << j.dump();
}

// A well-formed manifest with an unsupported version is reported as structured
// unresolved entries (original selectors + roles preserved), never a bare
// prose error and never a silent hydration.
TEST_F(ContextResolutionFixture, UnsupportedVersionIsStructuredUnresolved) {
    auto j = load({{"v", "9.9"},
                   {"r", {{{"f", "dup_a.go"}, {"s", "Dup"}, {"role", "primary"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["refs"].size(), 0u) << "v=9.9 must not hydrate: " << j.dump();
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "unsupported_version");
    EXPECT_EQ(j["unresolved"][0]["file"], "dup_a.go");
    EXPECT_EQ(j["unresolved"][0]["role"], "primary");
    EXPECT_EQ(j["stats"]["unresolved_count"], 1) << j.dump();
}

// A top-level version of the wrong type (numeric) is malformed input and fails
// explicitly — it must never be read as "absent" and default to a supported
// version (which would silently hydrate under a misread schema).
TEST_F(ContextResolutionFixture, NumericVersionFailsExplicitly) {
    nlohmann::json params = {
        {"operation", "load"},
        {"from_string", R"({"v":99,"r":[{"f":"dup_a.go","s":"Dup"}]})"}};
    auto r = handle_context(params, *indexer_, temp_dir_.string());
    EXPECT_TRUE(r.is_error)
        << "a non-string version must fail, not default to 1.0: " << r.text;
}

// A per-ref selector of the wrong type (a line bound that is a string) is
// isolated as invalid_ref; the well-formed sibling ref still hydrates and the
// malformed selector + role survive in the unresolved entry.
TEST_F(ContextResolutionFixture, MalformedRefIsolatedNotWholeLoadAbort) {
    auto j = load({{"r",
                    {{{"f", "dup_a.go"}, {"s", "Dup"}, {"role", "primary"}},
                     {{"f", "ghost.go"},
                      {"s", "GhostOnly"},
                      {"l", {{"s", "bad"}, {"e", 2}}},
                      {"role", "broken"}}}}});
    ASSERT_FALSE(j.contains("__error__"))
        << "a bad selector must not abort the load: " << j.dump();
    EXPECT_EQ(j["refs"].size(), 1u) << j.dump();
    EXPECT_EQ(j["refs"][0]["file"], "dup_a.go");
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "invalid_ref");
    EXPECT_EQ(j["unresolved"][0]["file"], "ghost.go");
    EXPECT_EQ(j["unresolved"][0]["symbol"], "GhostOnly");
    EXPECT_EQ(j["unresolved"][0]["role"], "broken");
}

// A wrong-typed file selector must NOT be silently dropped — dropping it would
// turn a file-scoped identity into a global symbol-only lookup (cross-file
// substitution). It is isolated as invalid_ref with the symbol retained.
TEST_F(ContextResolutionFixture, WrongTypedFileSelectorIsInvalidRefNotGlobal) {
    auto j = load({{"r", {{{"f", 123}, {"s", "Dup"}, {"role", "contract"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["refs"].size(), 0u)
        << "a bad file type must not degrade to a global Dup match: "
        << j.dump();
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "invalid_ref");
    EXPECT_EQ(j["unresolved"][0]["symbol"], "Dup");
    EXPECT_EQ(j["unresolved"][0]["role"], "contract");
}

// A ref whose only selector keys are verbose `file`/`symbol` carries no
// honoured selector (f/s are compact-only on the ref level). At the resolver it
// must be classified invalid_ref and must NOT be pushed into refs as an empty
// accepted ref, and its raw selector strings must survive in the report. This
// is the pre-f1d0996 rejection contract, now surfaced per-ref rather than as a
// top-level error.
TEST(ContextManifestParse, VerboseSelectorRefIsInvalidRefNotEmptyRef) {
    nlohmann::json j = {
        {"r", {{{"file", "dup_a.go"}, {"symbol", "Dup"}, {"role", "contract"}}}}};
    ContextManifest out;
    std::vector<UnresolvedRef> invalid;
    auto err = manifest_from_json(j, out, invalid);
    EXPECT_TRUE(err.empty()) << "per-ref problems must not abort the load";
    EXPECT_TRUE(out.refs.empty())
        << "a selector-less ref must never enter refs as an empty accepted ref";
    ASSERT_EQ(invalid.size(), 1u);
    EXPECT_EQ(invalid[0].reason, RefResolution::InvalidRef);
    EXPECT_EQ(invalid[0].file, "dup_a.go") << "raw verbose file selector preserved";
    EXPECT_EQ(invalid[0].symbol, "Dup") << "raw verbose symbol selector preserved";
    EXPECT_EQ(invalid[0].role, "contract");
}

// A bare `{}` ref likewise yields no honoured selector: it is invalid_ref, not
// an empty accepted ref. Asserted at the resolver because the load path's
// hydrate step masks an empty ref into an identically-shaped unresolved entry,
// so only a direct parse distinguishes "never entered refs" from "entered refs
// and was rejected during hydration".
TEST(ContextManifestParse, BareObjectRefIsInvalidRefNotEmptyRef) {
    nlohmann::json j = {
        {"r", nlohmann::json::array({nlohmann::json::object()})}};
    ContextManifest out;
    std::vector<UnresolvedRef> invalid;
    auto err = manifest_from_json(j, out, invalid);
    EXPECT_TRUE(err.empty()) << "a bad ref must not abort the load";
    EXPECT_TRUE(out.refs.empty())
        << "a bare {} ref must never enter refs as an empty accepted ref";
    ASSERT_EQ(invalid.size(), 1u);
    EXPECT_EQ(invalid[0].reason, RefResolution::InvalidRef);
}

// An `l` object that carries no honoured bound (a bare `{}` line range) yields
// no valid line range, so — like a selector-less ref — it must be classified
// invalid_ref at the resolver and must NOT enter refs as an empty accepted ref.
TEST(ContextManifestParse, EmptyLineRangeObjectRefIsInvalidRefNotEmptyRef) {
    nlohmann::json j = {
        {"r", nlohmann::json::array(
                  {{{"l", nlohmann::json::object()}}})}};
    ContextManifest out;
    std::vector<UnresolvedRef> invalid;
    auto err = manifest_from_json(j, out, invalid);
    EXPECT_TRUE(err.empty()) << "a bad ref must not abort the load";
    EXPECT_TRUE(out.refs.empty())
        << "a ref whose only selector is an empty {} line range must never "
           "enter refs as an accepted ref";
    ASSERT_EQ(invalid.size(), 1u);
    EXPECT_EQ(invalid[0].reason, RefResolution::InvalidRef);
}

// End-to-end through the load handler: a selector-less verbose ref never counts
// as a resolved ref, yet a well-formed sibling still hydrates and the load
// returns no top-level error. The verbose selectors survive in the unresolved
// entry (which the hydrate-mask path would have lost).
TEST_F(ContextResolutionFixture,
       VerboseSelectorRefIsInvalidRefAndIsolatesValidSibling) {
    auto j = load({{"r",
                    {{{"f", "dup_a.go"}, {"s", "Dup"}, {"role", "primary"}},
                     {{"file", "ghost.go"},
                      {"symbol", "GhostOnly"},
                      {"role", "contract"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    ASSERT_EQ(j["refs"].size(), 1u) << j.dump();
    EXPECT_EQ(j["refs"][0]["file"], "dup_a.go");
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "invalid_ref");
    EXPECT_EQ(j["unresolved"][0]["file"], "ghost.go");
    EXPECT_EQ(j["unresolved"][0]["symbol"], "GhostOnly");
    EXPECT_EQ(j["unresolved"][0]["role"], "contract");
    EXPECT_EQ(j["stats"]["refs_loaded"], 1) << j.dump();
}

// The TOP-LEVEL verbose aliases (task/project_root/refs) are a DELIBERATE,
// load-only accommodation — distinct from the stricter per-ref `f`/`s` contract
// the tests above enforce. Karpathy rule 6 (no silent fallback) requires they
// surface on stderr while STILL loading the manifest. This always-on test pins
// both halves: it captures std::cerr around a real context_manifest load whose
// top level carries verbose `task`, `project_root` and a non-empty verbose
// `refs` array holding one valid compact `{f, s}` ref, and asserts (a) the
// "lci: warning: context_manifest accepted verbose key" line is emitted once per
// aliased key and (b) the ref still hydrates (one resolved ref, none unresolved,
// no top-level error). Guards against the top-level fallback being tightened
// into a rejection, and against the warning being dropped.
TEST_F(ContextResolutionFixture,
       TopLevelVerboseKeysWarnOnStderrAndStillLoadRefs) {
    auto manifest = nlohmann::json{
        {"task", "top-level verbose"},         // verbose alias for t
        {"project_root", temp_dir_.string()},  // verbose alias for p
        {"refs", nlohmann::json::array(        // verbose alias for r
            {{{"f", "dup_a.go"}, {"s", "Dup"}}})}};

    std::ostringstream capture;
    auto* old_cerr = std::cerr.rdbuf(capture.rdbuf());
    auto j = load(manifest);
    std::cerr.rdbuf(old_cerr);  // restore before asserting on captured text

    // (b) The accommodation still loads: the compact ref nested under the
    // verbose top-level `refs` array resolves, with nothing spuriously dropped.
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    ASSERT_EQ(j["refs"].size(), 1u) << j.dump();
    EXPECT_EQ(j["refs"][0]["file"], "dup_a.go");
    EXPECT_EQ(j["refs"][0]["symbol"], "Dup");
    EXPECT_EQ(j["stats"]["unresolved_count"], 0) << j.dump();
    EXPECT_EQ(j["stats"]["refs_loaded"], 1) << j.dump();

    // (a) The accommodation still warns, once per aliased key.
    const std::string out = capture.str();
    EXPECT_NE(out.find("lci: warning: context_manifest accepted verbose key"),
              std::string::npos)
        << "top-level verbose keys must warn, not be silently accepted: " << out;
    EXPECT_NE(out.find("verbose key 'task'"), std::string::npos) << out;
    EXPECT_NE(out.find("verbose key 'project_root'"), std::string::npos) << out;
    EXPECT_NE(out.find("verbose key 'refs'"), std::string::npos) << out;
}

// End-to-end (MCP dispatch): a ref whose only selector is an empty `{}` line
// range carries no honoured selector. The load path must report it as an
// invalid_ref unresolved entry, NOT let it enter refs and be masked by hydrate
// into a misleading `missing_file` (the shape seen when has_line_range was set
// from a bound-less `l` object).
TEST_F(ContextResolutionFixture, EmptyLineRangeObjectIsInvalidRefNotMissingFile) {
    auto j = load({{"r", {{{"l", nlohmann::json::object()}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["refs"].size(), 0u)
        << "an empty {} line range must never be accepted as a resolved ref: "
        << j.dump();
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "invalid_ref")
        << "no honoured selector is invalid_ref, not the hydration-masking "
           "missing_file: "
        << j.dump();
    EXPECT_EQ(j["stats"]["refs_loaded"], 0) << j.dump();
}

// A pure line-range ref (file + line range, no symbol) keeps literal
// current-index line semantics in EVERY format. format=outline must not widen
// it into a whole-file listing that drops the saved range and the
// line_range_literal marker; it slices the named lines and flags them literal.
TEST_F(ContextResolutionFixture, OutlineHonoursLiteralLineRangeForPureLineRef) {
    nlohmann::json manifest = {
        {"r", {{{"f", "shift.go"}, {"l", {{"s", 3}, {"e", 3}}}}}}};
    nlohmann::json params = {{"operation", "load"},
                             {"format", "outline"},
                             {"from_string", manifest.dump()}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    ASSERT_EQ(j["refs"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"].size(), 0u) << j.dump();
    const auto& r = j["refs"][0];
    EXPECT_TRUE(r.contains("line_range_literal"))
        << "a pure line-range ref must identify the literal-line limitation "
           "in outline format too: "
        << r.dump();
    EXPECT_EQ(r["line_range_literal"], true) << r.dump();
    EXPECT_EQ(r["lines"], (nlohmann::json{{"start", 3}, {"end", 3}}))
        << "the saved literal range must be preserved, not zeroed by a "
           "whole-file outline: "
        << r.dump();
    EXPECT_NE(r["source"].get<std::string>().find("Filler"), std::string::npos)
        << "must return the literal line 3 body, not the whole-file symbol "
           "listing: "
        << r.dump();
}

// -- format=outline must not bypass symbol identity resolution (B1) ----------

TEST_F(ContextResolutionFixture, OutlineIgnoresSymbolThatIsNotInFile) {
    ExpansionEngine engine(*indexer_);
    ContextRef ref;
    ref.file = "ghost.go";  // no Dup here; the other files have one
    ref.symbol = "Dup";
    auto result =
        engine.hydrate_reference(ref, FormatType::Outline, temp_dir_.string());
    EXPECT_NE(result.reason, RefResolution::Resolved)
        << "outline must not return a full-file listing labelled with a symbol "
           "that is not in this file: "
        << result.ref.source;
    EXPECT_TRUE(result.ref.source.empty()) << result.ref.source;
}

TEST_F(ContextResolutionFixture, OutlineMissingSymbolIsUnresolved) {
    nlohmann::json manifest = {
        {"r", {{{"f", "ghost.go"}, {"s", "DefinitelyAbsent"}}}}};
    nlohmann::json params = {{"operation", "load"},
                             {"format", "outline"},
                             {"from_string", manifest.dump()}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j["refs"].size(), 0u) << j.dump();
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "missing_symbol") << j.dump();
}

// =============================================================================
// Expansion source identity (B5): the same file-scoped, never-substitute,
// never-guess rule as hydration must apply to expansion directives.
// =============================================================================

class ContextExpansionFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_ctx_expand_");
        std::filesystem::create_directories(temp_dir_);
        // An ambiguous type name in one file (two same-name interfaces): an
        // expansion directive must not pick one of them.
        write_file(temp_dir_ / "two_iface.go",
                   "package p\n"
                   "\n"
                   "type Widget interface{ A() }\n"
                   "\n"
                   "type Widget interface{ B() }\n");
        // A helper that exists in another file only: expanding it from this
        // file must never borrow the other file's definitions.
        write_file(temp_dir_ / "elsewhere.go",
                   "package p\n"
                   "\n"
                   "type Widget interface{ Z() }\n");
        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());
    }
    void TearDown() override {
        indexer_.reset();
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
};

// An ambiguous same-file symbol with an expansion directive resolves to
// unresolved (ambiguous_symbol) — the identity gate runs before expansion, so
// no single candidate is silently chosen.
TEST_F(ContextExpansionFixture, AmbiguousExpansionSourceIsNeverAGuess) {
    ExpansionEngine engine(*indexer_);
    ContextRef ref;
    ref.file = "two_iface.go";
    ref.symbol = "Widget";
    ref.expansions = {"implementations"};
    auto result =
        engine.hydrate_reference(ref, FormatType::Full, temp_dir_.string());
    EXPECT_EQ(result.reason, RefResolution::AmbiguousSymbol)
        << "Widget is ambiguous in two_iface.go; hydration must report it, "
           "not pick one, so apply_expansions never sees a guessed source";
    ExpansionTally tally;
    absl::flat_hash_set<std::string> emitted;
    tally.emitted_keys = &emitted;
    auto applied = engine.apply_expansions(
        ref, result.ref, FormatType::Full, temp_dir_.string(), tally);
    EXPECT_TRUE(applied.expanded.empty())
        << "an ambiguous source must expand to nothing";
}

// =============================================================================
// Mixed working sets: targeted source for selected symbols + outline for files
// (task 01M2VE7HEVAGPHFB262RV456ZF)
//
// A real working set names a few symbols precisely AND several whole files that
// are only relevant as context. One manifest load must return the targeted
// source for the symbol refs and a compact symbol outline for the file-only
// refs, preserving input order and roles, and it must never fabricate or
// silently read a whole file body for a file-only ref.
// =============================================================================

class ContextOutlineFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_ctx_outline_");
        std::filesystem::create_directories(temp_dir_);

        write_file(temp_dir_ / "main.go",
                   "package p\n"
                   "\n"
                   "func main() {\n"
                   "\tAlpha()\n"
                   "}\n");
        // Two symbols in one file, each with a body token distinct enough to
        // prove an outline lists names without copying bodies.
        write_file(temp_dir_ / "helpers.go",
                   "package p\n"
                   "\n"
                   "func Alpha() int { return 101 }\n"
                   "\n"
                   "func Beta() int { return 202 }\n");
        // An indexed file that yields no symbols at all: a contract manifest.
        write_file(temp_dir_ / "contract.json",
                   "{\n  \"schema\": \"order.v1\",\n  \"fields\": [\"id\", \"qty\"]\n}\n");
        // A zero-byte file: honest status for an empty file.
        write_file(temp_dir_ / "empty.go", "");

        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());

        // Written AFTER indexing: exists on disk but never entered the index —
        // the honest "unindexed" case, distinct from "missing file".
        write_file(temp_dir_ / "late.go",
                   "package p\n\nfunc LateOnly() int { return 999 }\n");
    }
    void TearDown() override {
        indexer_.reset();
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }
    static void write_file(const std::filesystem::path& path,
                           const std::string& content) {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path);
        out << content;
        out.flush();
    }
    nlohmann::json load(nlohmann::json manifest,
                        const std::string& format = "") {
        nlohmann::json params = {{"operation", "load"},
                                 {"from_string", manifest.dump()}};
        if (!format.empty()) params["format"] = format;
        auto result = handle_context(params, *indexer_, temp_dir_.string());
        if (result.is_error) {
            return nlohmann::json{{"__error__", result.text}};
        }
        return nlohmann::json::parse(result.text);
    }
    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
};

// One load returns targeted source for each selected symbol and an outline for
// the file-only ref, preserving input order and roles. Two symbols living in
// the same file are resolved independently; the file-only ref for that same
// file coexists with them and lists both without copying their bodies.
TEST_F(ContextOutlineFixture, MixedLoadReturnsTargetedSourceAndFileOutline) {
    auto j = load({{"r",
                    {{{"f", "main.go"}, {"s", "main"}, {"role", "modify"}},
                     {{"f", "helpers.go"}, {"s", "Alpha"}, {"role", "contract"}},
                     {{"f", "helpers.go"}, {"s", "Beta"}, {"role", "verify"}},
                     {{"f", "helpers.go"}, {"role", "pattern"}},
                     {{"f", "contract.json"}, {"role", "boundary"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["unresolved"].size(), 0u) << j.dump();
    // Order preserved: five resolved refs, in manifest order.
    ASSERT_EQ(j["refs"].size(), 5u) << j.dump();
    EXPECT_EQ(j["refs"][0]["file"], "main.go");
    EXPECT_EQ(j["refs"][0]["role"], "modify");
    EXPECT_EQ(j["refs"][1]["file"], "helpers.go");
    EXPECT_EQ(j["refs"][1]["symbol"], "Alpha");
    EXPECT_EQ(j["refs"][1]["role"], "contract");
    EXPECT_EQ(j["refs"][2]["symbol"], "Beta");
    EXPECT_EQ(j["refs"][2]["role"], "verify");
    EXPECT_EQ(j["refs"][3]["role"], "pattern");
    EXPECT_EQ(j["refs"][4]["role"], "boundary");

    // Selected symbols hydrate to their targeted body (body token present).
    EXPECT_NE(j["refs"][1]["source"].get<std::string>().find("return 101"),
              std::string::npos)
        << j["refs"][1].dump();
    EXPECT_NE(j["refs"][2]["source"].get<std::string>().find("return 202"),
              std::string::npos)
        << j["refs"][2].dump();

    // The file-only helpers.go ref is an outline: it lists both symbols with
    // kind, but copies neither body.
    const std::string outline = j["refs"][3]["source"].get<std::string>();
    EXPECT_NE(outline.find("Alpha"), std::string::npos) << outline;
    EXPECT_NE(outline.find("Beta"), std::string::npos) << outline;
    EXPECT_NE(outline.find("function"), std::string::npos) << outline;
    EXPECT_EQ(outline.find("return 101"), std::string::npos)
        << "outline must not copy the body: " << outline;
    EXPECT_EQ(outline.find("return 202"), std::string::npos) << outline;

    // The contract.json file is indexed but yields no symbols: its outline is
    // legitimately empty, never an error and never the file body.
    EXPECT_EQ(j["refs"][4]["source"].get<std::string>(), "")
        << "an empty outline is valid for an existing no-symbol file";
    EXPECT_EQ(j["refs"][4].find("schema"), j["refs"][4].end())
        << "must not silently read the whole contract file: "
        << j["refs"][4].dump();

    // Only the three symbol refs count as hydrated symbols.
    EXPECT_EQ(j["stats"]["refs_loaded"], 5) << j.dump();
    EXPECT_EQ(j["stats"]["symbols_hydrated"], 3) << j.dump();
    EXPECT_EQ(j["stats"]["unresolved_count"], 0) << j.dump();
}

// The outline for a file-only ref carries an existing file's honest empty
// result, and its role/note survive the round trip through the hydrate path.
TEST_F(ContextOutlineFixture, NoSymbolExistingFileIsValidEmptyOutline) {
    ExpansionEngine engine(*indexer_);
    ContextRef ref;
    ref.file = "contract.json";
    ref.role = "contract";
    ref.note = "order schema";
    auto r = engine.hydrate_reference(ref, FormatType::Full, temp_dir_.string());
    ASSERT_TRUE(r.error.empty()) << r.error;
    EXPECT_EQ(r.reason, RefResolution::Resolved);
    EXPECT_TRUE(r.ref.source.empty()) << r.ref.source;
    EXPECT_EQ(r.ref.role, "contract");
    EXPECT_EQ(r.ref.note, "order schema");
}

// A file that is not in the index but exists on disk (a gitignored/excluded or
// since-created file) is reported honestly as not_indexed — the engine must not
// read the whole file off disk to fabricate an outline.
TEST_F(ContextOutlineFixture, UnindexedFileIsNotIndexedNotWholeFileRead) {
    auto j = load({{"r", {{{"f", "late.go"}, {"role", "boundary"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["refs"].size(), 0u) << j.dump();
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "not_indexed") << j.dump();
    EXPECT_EQ(j["unresolved"][0]["file"], "late.go") << j.dump();
    EXPECT_EQ(j["unresolved"][0]["role"], "boundary") << j.dump();
    // The unindexed file's body must never leak into the response.
    EXPECT_EQ(j.dump().find("LateOnly"), std::string::npos) << j.dump();
    EXPECT_EQ(j.dump().find("return 999"), std::string::npos) << j.dump();
}

// A file that does not exist anywhere is missing_file — distinct from the
// on-disk-but-unindexed case above, so a typo'd path is never mistaken for an
// excluded file.
TEST_F(ContextOutlineFixture, NonexistentFileIsMissingFile) {
    auto j = load({{"r", {{{"f", "nowhere.go"}, {"role", "boundary"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["refs"].size(), 0u) << j.dump();
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "missing_file") << j.dump();
    EXPECT_EQ(j["unresolved"][0]["file"], "nowhere.go") << j.dump();
}

// The zero-byte `empty.go` fixture must actually be hydrated, and its honest
// outcome — an existing file that resolves to a valid empty outline — pinned as
// DISTINCT from the two non-resolving file-only cases: a file present on disk
// but never indexed (not_indexed) and a file absent everywhere (missing_file).
// One load carries all three so a reader sees the three statuses side by side:
// the empty outline must never be mistaken for a failure (it lands in refs, not
// unresolved), and neither a typo'd nor an excluded path may masquerade as it.
TEST_F(ContextOutlineFixture,
       ExistingEmptyFileResolvesEmptyOutlineDistinctFromMissingAndUnindexed) {
    // Guard against a vacuous pass: the fixture really is a zero-byte file, or
    // "existing-empty" is not what is under test.
    const auto empty_path = temp_dir_ / "empty.go";
    ASSERT_TRUE(std::filesystem::exists(empty_path)) << empty_path;
    ASSERT_EQ(std::filesystem::file_size(empty_path), 0u)
        << "the existing-empty case requires a genuine zero-byte file";

    // Through the expander directly: an existing empty file hydrates to a
    // resolved, empty outline with no error, and role/note round-trip.
    ExpansionEngine engine(*indexer_);
    ContextRef eRef;
    eRef.file = "empty.go";
    eRef.role = "contract";
    eRef.note = "empty placeholder";
    auto hydrated =
        engine.hydrate_reference(eRef, FormatType::Full, temp_dir_.string());
    ASSERT_TRUE(hydrated.error.empty()) << hydrated.error;
    EXPECT_EQ(hydrated.reason, RefResolution::Resolved);
    EXPECT_TRUE(hydrated.ref.source.empty()) << hydrated.ref.source;
    EXPECT_EQ(hydrated.ref.role, "contract");
    EXPECT_EQ(hydrated.ref.note, "empty placeholder");

    // End-to-end through the loader: all three file-only cases in one manifest.
    auto j = load({{"r",
                    {{{"f", "empty.go"}, {"role", "boundary"}},
                     {{"f", "late.go"}, {"role", "boundary"}},
                     {{"f", "nowhere.go"}, {"role", "boundary"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();

    // Only the existing empty file resolves; its outline is legitimately empty,
    // never the file body and never a fabricated symbol.
    ASSERT_EQ(j["refs"].size(), 1u) << j.dump();
    EXPECT_EQ(j["refs"][0]["file"], "empty.go") << j.dump();
    EXPECT_TRUE(j["refs"][0]["source"].get<std::string>().empty())
        << j["refs"][0].dump();
    EXPECT_EQ(j["refs"][0]["role"], "boundary") << j.dump();
    // An empty file hydrates no symbol.
    EXPECT_EQ(j["stats"]["refs_loaded"], 1) << j.dump();
    EXPECT_EQ(j["stats"]["symbols_hydrated"], 0) << j.dump();

    // The other two are unresolved with distinct honest statuses, in input order.
    ASSERT_EQ(j["unresolved"].size(), 2u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["file"], "late.go") << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "not_indexed") << j.dump();
    EXPECT_EQ(j["unresolved"][1]["file"], "nowhere.go") << j.dump();
    EXPECT_EQ(j["unresolved"][1]["reason"], "missing_file") << j.dump();
    EXPECT_EQ(j["stats"]["unresolved_count"], 2) << j.dump();
}

// A file-only ref keeps the literal-outline semantics: it is a listing, never a
// body, under every explicit global format too, while a symbol ref under
// format=signatures still returns exactly one line.
TEST_F(ContextOutlineFixture, FileOnlyOutlineAndSymbolSignaturesPreserved) {
    auto j = load({{"r",
                    {{{"f", "helpers.go"}, {"role", "pattern"}},
                     {{"f", "helpers.go"}, {"s", "Alpha"}, {"role", "modify"}}}}},
                  "signatures");
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    ASSERT_EQ(j["refs"].size(), 2u) << j.dump();
    // file-only → outline lists both symbols (a listing, not one line).
    const std::string outline = j["refs"][0]["source"].get<std::string>();
    EXPECT_NE(outline.find("Alpha"), std::string::npos) << outline;
    EXPECT_NE(outline.find("Beta"), std::string::npos) << outline;
    // symbol ref under signatures → a single line (no body newline), not the
    // full multi-line excerpt the Full format would return for the same ref.
    const std::string sig = j["refs"][1]["source"].get<std::string>();
    EXPECT_EQ(sig.find('\n'), std::string::npos) << sig;
    EXPECT_NE(sig.find("Alpha"), std::string::npos) << sig;
}

// -- Actual MCP server tools/call dispatch (B6) ------------------------------
//
// The prior context tests called handle_context directly. These drive the real
// JSON-RPC transport: a registered tool invoked through McpServer::dispatch_wire
// with a tools/call frame, so the wire error envelope and the compact-key
// contract are exercised end to end.

class ContextWireFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_ctx_wire_");
        std::filesystem::create_directories(temp_dir_);
        write_file(temp_dir_ / "dup_a.go",
                   "package p\n\nfunc Dup() int { return 1 }\n");
        write_file(temp_dir_ / "dup_b.go",
                   "package p\n\nfunc Dup() int { return 2 }\n");
        write_file(temp_dir_ / "ghost.go",
                   "package p\n\nfunc GhostOnly() int { return 7 }\n");
        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());
        server_ = std::make_unique<McpServer>(config, *indexer_, nullptr);
        register_context_handlers(*server_, indexer_.get());
    }
    void TearDown() override {
        server_.reset();
        indexer_.reset();
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }
    static void write_file(const std::filesystem::path& path,
                           const std::string& content) {
        std::ofstream out(path);
        out << content;
    }
    // Builds a real tools/call frame for the `context` tool and returns the
    // parsed {payload, isError} of the JSON-RPC response.
    struct WireResult {
        nlohmann::json payload;
        bool is_error{};
    };
    WireResult call(nlohmann::json arguments) {
        nlohmann::json frame = {
            {"jsonrpc", "2.0"},
            {"id", 1},
            {"method", "tools/call"},
            {"params", {{"name", "context"}, {"arguments", arguments}}}};
        auto raw = server_->dispatch_wire(frame.dump());
        WireResult out;
        auto resp = nlohmann::json::parse(raw);
        out.is_error = resp.contains("result") &&
                       resp["result"].value("isError", false);
        if (out.is_error) {
            out.payload = nlohmann::json{
                "__error__",
                resp["result"]["content"][0]["text"].get<std::string>()};
        } else {
            out.payload = nlohmann::json::parse(
                resp["result"]["content"][0]["text"].get<std::string>());
        }
        return out;
    }
    WireResult load(nlohmann::json manifest) {
        return call({{"operation", "load"},
                     {"from_string", manifest.dump()}});
    }
    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<McpServer> server_;
};

TEST_F(ContextWireFixture, WireNoCrossFileSubstitution) {
    auto r = load({{"r", {{{"f", "ghost.go"}, {"s", "Dup"}, {"role", "contract"}}}}});
    ASSERT_FALSE(r.is_error);
    EXPECT_EQ(r.payload["refs"].size(), 0u);
    ASSERT_EQ(r.payload["unresolved"].size(), 1u) << r.payload.dump();
    EXPECT_EQ(r.payload["unresolved"][0]["reason"], "missing_symbol");
    auto dumped = r.payload.dump();
    EXPECT_EQ(dumped.find("return 1"), std::string::npos);
    EXPECT_EQ(dumped.find("return 2"), std::string::npos);
}

TEST_F(ContextWireFixture, WireOutlineAbsentSymbolIsUnresolved) {
    auto r = call({{"operation", "load"},
                   {"format", "outline"},
                   {"from_string",
                    nlohmann::json{{"r",
                                    {{{"f", "ghost.go"},
                                      {"s", "DefinitelyAbsent"}}}}}
                        .dump()}});
    ASSERT_FALSE(r.is_error);
    EXPECT_EQ(r.payload["refs"].size(), 0u)
        << "outline must not mask a missing symbol with a file listing: "
        << r.payload.dump();
    ASSERT_EQ(r.payload["unresolved"].size(), 1u);
    EXPECT_EQ(r.payload["unresolved"][0]["reason"], "missing_symbol");
}

TEST_F(ContextWireFixture, WireNumericVersionFailsOnWire) {
    auto r = call({{"operation", "load"},
                   {"from_string",
                    R"({"v":99,"r":[{"f":"dup_a.go","s":"Dup"}]})"}});
    EXPECT_TRUE(r.is_error)
        << "a non-string version must be a wire error, not a default: "
        << (r.payload.contains("__error__") ? r.payload["__error__"]
                                             : r.payload);
}

TEST_F(ContextWireFixture, WireMalformedRefIsolated) {
    auto r = load({{"r",
                    {{{"f", "dup_a.go"}, {"s", "Dup"}, {"role", "primary"}},
                     {{"f", "dup_b.go"},
                      {"l", {{"s", "oops"}, {"e", 3}}},
                      {"role", "bad"}}}}});
    ASSERT_FALSE(r.is_error)
        << "one malformed ref must not abort the whole tools/call: "
        << r.payload.dump();
    EXPECT_EQ(r.payload["refs"].size(), 1u) << r.payload.dump();
    ASSERT_EQ(r.payload["unresolved"].size(), 1u);
    EXPECT_EQ(r.payload["unresolved"][0]["reason"], "invalid_ref");
    EXPECT_EQ(r.payload["unresolved"][0]["role"], "bad");
}

// A mixed working set over the real tools/call wire: one targeted symbol ref
// hydrates to its source, one file-only ref hydrates to the file's outline,
// with roles and input order preserved. This is the transport-level door the
// feature actually ships through.
TEST_F(ContextWireFixture, WireMixedSourceAndOutlineManifest) {
    auto r = load({{"r",
                    {{{"f", "dup_a.go"}, {"s", "Dup"}, {"role", "modify"}},
                     {{"f", "ghost.go"}, {"role", "pattern"}}}}});
    ASSERT_FALSE(r.is_error) << r.payload.dump();
    ASSERT_EQ(r.payload["refs"].size(), 2u) << r.payload.dump();
    EXPECT_EQ(r.payload["unresolved"].size(), 0u) << r.payload.dump();
    // First ref: targeted body of Dup in dup_a.go.
    EXPECT_EQ(r.payload["refs"][0]["file"], "dup_a.go");
    EXPECT_EQ(r.payload["refs"][0]["role"], "modify");
    EXPECT_NE(r.payload["refs"][0]["source"].get<std::string>().find("return 1"),
              std::string::npos)
        << r.payload["refs"][0].dump();
    // Second ref: file-only outline of ghost.go lists GhostOnly by kind, no body.
    const std::string outline =
        r.payload["refs"][1]["source"].get<std::string>();
    EXPECT_EQ(r.payload["refs"][1]["role"], "pattern");
    EXPECT_NE(outline.find("GhostOnly"), std::string::npos) << outline;
    EXPECT_NE(outline.find("function"), std::string::npos) << outline;
    EXPECT_EQ(outline.find("return 7"), std::string::npos)
        << "outline must not copy the body: " << outline;
    EXPECT_EQ(r.payload["stats"]["symbols_hydrated"], 1) << r.payload.dump();
}

TEST_F(ContextWireFixture, WireUnsupportedVersionStructured) {
    auto r = load({{"v", "2.5"},
                   {"r", {{{"f", "dup_a.go"}, {"s", "Dup"}, {"role", "p"}}}}});
    ASSERT_FALSE(r.is_error)
        << "unsupported_version is a structured result, not a wire error: "
        << r.payload.dump();
    EXPECT_EQ(r.payload["refs"].size(), 0u);
    ASSERT_EQ(r.payload["unresolved"].size(), 1u);
    EXPECT_EQ(r.payload["unresolved"][0]["reason"], "unsupported_version");
    EXPECT_EQ(r.payload["unresolved"][0]["role"], "p");
}

// Through the real tools/call wire, a budget too small to fit even the minimal
// envelope is an isError envelope carrying the typed budget_too_small code —
// never a truncated-but-oversized or silently-clipped payload.
TEST_F(ContextWireFixture, WireBudgetTooSmallIsTypedErrorOnWire) {
    nlohmann::json manifest = {
        {"r", {{{"f", "dup_a.go"}, {"s", "Dup"}}}}};
    auto r = call({{"operation", "load"},
                   {"from_string", manifest.dump()},
                   {"max_tokens", 1}});
    ASSERT_TRUE(r.is_error) << r.payload.dump();
    auto j = nlohmann::json::parse(r.payload[1].get<std::string>());
    EXPECT_EQ(j.value("code", ""), "budget_too_small") << j.dump();
}

// Over the wire, the shared budget dedups duplicate primaries to one hydrated
// source and retains both requested roles as provenance.
TEST_F(ContextWireFixture, WireBudgetDedupsDuplicatePrimaries) {
    nlohmann::json manifest = {{"r",
                                {{{"f", "dup_a.go"},
                                  {"s", "Dup"},
                                  {"role", "primary"}},
                                 {{"f", "dup_a.go"},
                                  {"s", "Dup"},
                                  {"role", "boundary"}}}}};
    auto r = call({{"operation", "load"},
                   {"from_string", manifest.dump()},
                   {"max_tokens", 8000}});
    ASSERT_FALSE(r.is_error) << r.payload.dump();
    ASSERT_EQ(r.payload["refs"].size(), 1u) << r.payload.dump();
    auto prov = r.payload["refs"][0]["provenance"].dump();
    EXPECT_NE(prov.find("primary"), std::string::npos) << prov;
    EXPECT_NE(prov.find("boundary"), std::string::npos) << prov;
}

// A bounded load whose serialized response fits the budget reports a
// non-oversized estimate; a bounded request naming more refs than the input cap
// is a typed too_many_refs error on the wire.
TEST_F(ContextWireFixture, WireExcessInputRefsRejected) {
    nlohmann::json refs = nlohmann::json::array();
    for (int i = 0; i < 200; ++i) {
        refs.push_back(nlohmann::json{{"f", "dup_a.go"}, {"s", "Dup"}});
    }
    nlohmann::json manifest = {{"r", refs}};
    auto r = call({{"operation", "load"},
                   {"from_string", manifest.dump()},
                   {"max_tokens", 8000}});
    ASSERT_TRUE(r.is_error) << r.payload.dump();
    auto j = nlohmann::json::parse(r.payload[1].get<std::string>());
    EXPECT_EQ(j.value("code", ""), "too_many_refs") << j.dump();
}

// Through the real tools/call wire, a save-append of a wrong-typed selector ref
// must return an isError envelope whose text is an explicit validation error,
// not a generic "Internal error" (which is what an uncaught nlohmann type_error
// produced), and the on-disk manifest must be untouched.
TEST_F(ContextWireFixture, WireAppendWrongTypedRefFailsExplicitlyAndLeavesFile) {
    auto seed = call({{"operation", "save"},
                      {"to_file", "wire_append.json"},
                      {"task", "seed"},
                      {"refs", {{{"f", "dup_a.go"}, {"s", "Dup"}}}}});
    ASSERT_FALSE(seed.is_error) << seed.payload.dump();

    std::ifstream before(temp_dir_ / "wire_append.json", std::ios::binary);
    const std::string original((std::istreambuf_iterator<char>(before)),
                               std::istreambuf_iterator<char>());
    ASSERT_FALSE(original.empty());

    auto bad = call({{"operation", "save"},
                     {"to_file", "wire_append.json"},
                     {"append", true},
                     {"refs", {{{"f", "dup_b.go"}, {"s", "Dup"}},
                               {{"f", 42}, {"s", "Dup"}}}}});
    ASSERT_TRUE(bad.is_error) << bad.payload.dump();
    // The call() helper packs an isError envelope as ["__error__", text].
    const std::string msg = bad.payload[1].get<std::string>();
    EXPECT_EQ(msg.find("Internal error"), std::string::npos)
        << "an uncaught type_error is an internal error, not an explicit "
           "validation failure: "
        << msg;
    EXPECT_TRUE(msg.find("ref[") != std::string::npos)
        << "expected a ref-indexed validation message: " << msg;

    std::ifstream after(temp_dir_ / "wire_append.json", std::ios::binary);
    const std::string now((std::istreambuf_iterator<char>(after)),
                          std::istreambuf_iterator<char>());
    EXPECT_EQ(now, original) << "failed append must not touch the file: " << now;
}

// Same defect through the real tools/call wire: the manifest already on disk
// holds an invalid ref and every appended ref is valid. A well-parsed but
// truncated load that erased the invalid sibling used to merge-and-overwrite,
// returning ref_count=2 and losing the invalid entry silently. Now append
// refuses with an explicit error envelope and the file bytes must not move.
// Seeds are written with std::ofstream: save would reject them and could not
// produce the state under test.
TEST_F(ContextWireFixture,
       WireAppendToManifestWithInvalidExistingRefErrorsAndLeavesFile) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"verbose-only-second-ref",
         R"({"t":"seed","v":"1.0","r":[{"f":"dup_a.go","s":"Dup"},)"
         R"({"file":"dup_a.go","symbol":"Dup"}]})"},
        {"bare-object-second-ref",
         R"({"t":"seed","v":"1.0","r":[{"f":"dup_a.go","s":"Dup"},{}]})"},
        {"wrong-typed-second-ref",
         R"({"t":"seed","v":"1.0","r":[{"f":"dup_a.go","s":"Dup"},)"
         R"({"f":123,"s":"Dup"}]})"},
    };
    const std::string manifest_name = "wire_append_invalid_existing.json";
    const auto manifest_path = temp_dir_ / manifest_name;
    for (const auto& [label, seed_json] : cases) {
        {
            std::ofstream out(manifest_path,
                              std::ios::binary | std::ios::trunc);
            out << seed_json;
        }
        std::ifstream before(manifest_path, std::ios::binary);
        const std::string original((std::istreambuf_iterator<char>(before)),
                                   std::istreambuf_iterator<char>());
        ASSERT_EQ(original, seed_json) << label;

        auto r = call({{"operation", "save"},
                       {"to_file", manifest_name},
                       {"append", true},
                       {"refs", {{{"f", "dup_b.go"}, {"s", "Dup"}}}}});
        ASSERT_TRUE(r.is_error)
            << label << ": expected isError envelope, got: "
            << r.payload.dump();
        const std::string msg = r.payload[1].get<std::string>();
        EXPECT_NE(msg.find("cannot append"), std::string::npos)
            << label << ": " << msg;
        EXPECT_NE(msg.find("unreadable"), std::string::npos)
            << label << ": " << msg;
        EXPECT_EQ(msg.find("Internal error"), std::string::npos)
            << label << ": must not degrade to the generic fallback: " << msg;

        std::ifstream after(manifest_path, std::ios::binary);
        const std::string now((std::istreambuf_iterator<char>(after)),
                              std::istreambuf_iterator<char>());
        EXPECT_EQ(now, original)
            << label << ": refused append must not touch the file: " << now;
    }
}

// v1.0 (and the default empty version) remain supported.
TEST_F(ContextResolutionFixture, VersionOneZeroIsSupported) {
    auto j = load({{"v", "1.0"}, {"r", {{{"f", "dup_a.go"}, {"s", "Dup"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_EQ(j["unresolved"].size(), 0u) << j.dump();
    ASSERT_EQ(j["refs"].size(), 1u) << j.dump();
    EXPECT_EQ(j["refs"][0]["file"], "dup_a.go");
    EXPECT_NE(j["refs"][0]["source"].get<std::string>().find("return 1"),
              std::string::npos);
}

// Malformed top-level input fails explicitly (never an empty success).
TEST_F(ContextResolutionFixture, MalformedTopLevelFailsExplicitly) {
    nlohmann::json notjson = {{"operation", "load"}, {"from_string", "not json"}};
    auto r1 = handle_context(notjson, *indexer_, temp_dir_.string());
    EXPECT_TRUE(r1.is_error) << r1.text;

    nlohmann::json arr = {{"operation", "load"}, {"from_string", "[1,2,3]"}};
    auto r2 = handle_context(arr, *indexer_, temp_dir_.string());
    EXPECT_TRUE(r2.is_error) << r2.text;

    nlohmann::json norefs = {{"operation", "load"},
                             {"from_string", R"({"v":"1.0"})"}};
    auto r3 = handle_context(norefs, *indexer_, temp_dir_.string());
    EXPECT_TRUE(r3.is_error) << r3.text;
}

// One response can carry resolved refs and structured unresolved entries,
// with selectors and roles preserved for both sides.
TEST_F(ContextResolutionFixture, MixedResolvedAndUnresolvedRefs) {
    auto j = load({{"r",
                    {{{"f", "dup_a.go"}, {"s", "Dup"}, {"role", "primary"}},
                     {{"f", "dup_b.go"}, {"s", "Dup"}, {"role", "alt"}},
                     {{"f", "ghost.go"}, {"s", "Dup"}, {"role", "broken"}},
                     {{"f", "over.cpp"}, {"s", "compute"}, {"role", "amb"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    // Both named-file Dups resolve to their own bodies.
    ASSERT_EQ(j["refs"].size(), 2u) << j.dump();
    EXPECT_EQ(j["refs"][0]["file"], "dup_a.go");
    EXPECT_NE(j["refs"][0]["source"].get<std::string>().find("return 1"),
              std::string::npos);
    EXPECT_EQ(j["refs"][1]["file"], "dup_b.go");
    EXPECT_NE(j["refs"][1]["source"].get<std::string>().find("return 2"),
              std::string::npos);
    // ghost/Dup -> missing_symbol, over.cpp/compute -> ambiguous_symbol.
    ASSERT_EQ(j["unresolved"].size(), 2u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "missing_symbol");
    EXPECT_EQ(j["unresolved"][0]["role"], "broken");
    EXPECT_EQ(j["unresolved"][1]["reason"], "ambiguous_symbol");
    EXPECT_EQ(j["unresolved"][1]["role"], "amb");
    EXPECT_EQ(j["stats"]["unresolved_count"], 2) << j.dump();
    EXPECT_EQ(j["stats"]["refs_loaded"], 2) << j.dump();
}

// -- Resolver-level (ExpansionEngine) identity tests --------------------------

TEST_F(ContextResolutionFixture, ResolverRejectsCrossFileSubstitution) {
    ExpansionEngine engine(*indexer_);
    ContextRef ref;
    ref.file = "ghost.go";
    ref.symbol = "Dup";
    auto result =
        engine.hydrate_reference(ref, FormatType::Full, temp_dir_.string());
    EXPECT_FALSE(result.error.empty())
        << "ghost.go has no Dup; must not borrow another file's symbol";
    EXPECT_TRUE(result.ref.source.empty()) << result.ref.source;
}

TEST_F(ContextResolutionFixture, ResolverReportsSameFileAmbiguity) {
    ExpansionEngine engine(*indexer_);
    ContextRef ref;
    ref.file = "over.cpp";
    ref.symbol = "compute";
    auto result =
        engine.hydrate_reference(ref, FormatType::Full, temp_dir_.string());
    EXPECT_FALSE(result.error.empty())
        << "over.cpp/compute is overloaded; must not return the first match";
}

TEST_F(ContextResolutionFixture, ResolverIgnoresLineHintForSymbol) {
    ExpansionEngine engine(*indexer_);
    ContextRef ref;
    ref.file = "shift.go";
    ref.symbol = "Target";
    ref.line_range = {1, 2};
    ref.has_line_range = true;
    auto result =
        engine.hydrate_reference(ref, FormatType::Full, temp_dir_.string());
    ASSERT_TRUE(result.error.empty()) << result.error;
    EXPECT_EQ(result.ref.lines.start, 5)
        << "stale hint {1,2} must be ignored; Target is at line 5";
    EXPECT_NE(result.ref.source.find("return 99"), std::string::npos);
}

// A ref with no selector at all is a per-ref invalid_ref unresolved entry;
// it must NOT fail the whole load (unlike malformed top-level input) and the
// other refs still hydrate.
TEST_F(ContextResolutionFixture, SelectorlessRefBecomesInvalidRefEntry) {
    auto j = load({{"r",
                    {{{"f", "dup_a.go"}, {"s", "Dup"}, {"role", "primary"}},
                     {{"role", "junk"}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    ASSERT_EQ(j["refs"].size(), 1u) << j.dump();
    EXPECT_EQ(j["refs"][0]["file"], "dup_a.go");
    ASSERT_EQ(j["unresolved"].size(), 1u) << j.dump();
    EXPECT_EQ(j["unresolved"][0]["reason"], "invalid_ref");
    EXPECT_EQ(j["unresolved"][0]["role"], "junk");
}

// =============================================================================
// get_context relationships/semantic reads (task 01M1NCXFB391TT0BCYWX6JYT44)
//
// The semantic section's entry-point dependency scan used to walk every
// file's symbols and BFS by NAME from every discovered entry point on EVERY
// get_context request (O(corpus) per call, hash-order dependent), and the
// relationships section mixed live-tracker call-graph ids with the pinned
// snapshot's ids. These three tests pin the fixed contract: cost independent
// of file count, order identical across fresh processes, and every id read
// from the caller-pinned snapshot.
// =============================================================================

namespace {

constexpr const char* kCoreGoFiles[] = {
    // main.go -> handler_core -> leaf_fn (the reachability chain).
    "package main\n\nfunc main() {\n\thandler_core()\n}\n",
    "package main\n\nfunc handler_core() {\n\tleaf_fn()\n}\n",
    "package main\n\nfunc leaf_fn() int {\n\treturn 1\n}\n"};

// Writes `filler_count` Go files with 15 plain (non-entry-named) functions
// each, plus the 3-file core call chain. The core symbol graph is identical
// for any filler_count, so get_context cost on leaf_fn must be flat in
// filler_count once the per-request corpus walk is gone.
void write_entry_corpus(const std::filesystem::path& dir, int filler_count) {
    std::filesystem::create_directories(dir);
    const char* names[] = {"main.go", "handler.go", "leaf.go"};
    for (int i = 0; i < 3; ++i) {
        std::ofstream f(dir / names[i]);
        f << kCoreGoFiles[i];
    }
    for (int fi = 0; fi < filler_count; ++fi) {
        std::ofstream f(dir / ("filler_" + std::to_string(fi) + ".go"));
        f << "package f" << fi << "\n";
        for (int fn = 0; fn < 15; ++fn) {
            f << "func fill_" << fi << "_" << fn << "() int { return " << fn
              << " }\n";
        }
    }
}

CodeObjectID oid_for(const ReferenceTracker::Snapshot& snap,
                     const std::string& name) {
    auto syms = snap.find_symbols_by_name(name);
    EXPECT_EQ(syms.size(), 1u) << name;
    CodeObjectID oid;
    oid.file_id = syms.front()->symbol.file_id;
    oid.name = name;
    oid.type = syms.front()->symbol.type;
    oid.symbol_id = encode_symbol_id(syms.front()->id);
    return oid;
}

// A fully indexed corpus plus the engine answering get_context on `leaf_fn`.
// Held alive for the WHOLE measurement so the small and large corpora are
// timed inside one interleaved loop under identical conditions (the previous
// helper built+timed+torndown each corpus in its own phase: under `ctest -j4`
// one phase could catch a clean window and the other a scheduler stall, and
// the per-call cost is sub-millisecond, so the ratio was pure contention
// noise). The engine references the indexer, so both live here.
struct LeafCorpus {
    std::filesystem::path dir;
    std::unique_ptr<MasterIndex> indexer;
    std::unique_ptr<ContextLookupEngine> engine;
    CodeObjectID oid;
};

std::unique_ptr<LeafCorpus> make_leaf_corpus(int filler_count) {
    auto c = std::make_unique<LeafCorpus>();
    c->dir = lci::test::unique_temp_dir("lci_ctx_scale_");
    write_entry_corpus(c->dir, filler_count);
    Config config;
    config.project.root = c->dir.string();
    c->indexer = std::make_unique<MasterIndex>(config);
    if (!c->indexer->index_directory(c->dir.string())) return nullptr;
    c->engine = std::make_unique<ContextLookupEngine>(*c->indexer);
    auto snap = c->indexer->ref_tracker().pin();
    if (snap == nullptr) return nullptr;
    c->oid = oid_for(*snap, "leaf_fn");
    bool ok = false;
    c->engine->get_context(c->oid, ok);  // retire lazy-path cold starts
    if (!ok) return nullptr;
    return c;
}

// Mean per-call latency of a batch of kCalls get_context calls. Batching is
// the contention defence: a single call cannot be told apart from a scheduler
// preemption on a shared box, but a batch spans many scheduler windows, so
// its mean sits far above switch noise and its minimum over rounds converges
// on the uncontended floor.
double batch_get_context_ms(LeafCorpus& c, int k_calls) {
    bool ok = false;
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < k_calls; ++i) {
        auto ctx = c.engine->get_context(c.oid, ok);
        EXPECT_TRUE(ok);
        EXPECT_GT(ctx.semantic_context.entry_point_dependencies.size(), 0u)
            << "fixture must produce entry-point dependencies";
    }
    auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(t1 - t0).count() /
           static_cast<double>(k_calls);
}

}  // namespace

// 10x the files (same core symbol graph) must not cost 2x the get_context
// latency. The threshold is UNCHANGED from the original (ratio < 2.0): the
// property is flat-in-file-count, so the true ratio is ~1 and a genuine
// linear-in-files regression reads ~10x — 2.0 sits between them and does not
// need to move. Only the measurement is hardened: both corpora share one
// interleaved loop, every sample is a per-call mean over a batch, and the
// best-of-kRounds min drives each side to its uncontended floor. A baseline
// regression (per-request corpus walk) still fails: the large corpus pays
// ~10x per call, batching scales both sides by the same factor, so the ratio
// holds at ~10x.
TEST(ContextPerfTest, GetContextScalingRatioFlatInFileCount) {
    auto small = make_leaf_corpus(40);
    auto large = make_leaf_corpus(400);
    ASSERT_TRUE(small != nullptr);
    ASSERT_TRUE(large != nullptr);

    // A single get_context is ~10us — shorter than a scheduler switch — so a
    // one-call sample is indistinguishable from a preemption stall. A batch of
    // 512 calls is a ~5ms sample that spans the switch quantum; 25 interleaved
    // rounds let the per-side minimum settle on its uncontended floor.
    constexpr int kBatch = 512;
    constexpr int kRounds = 25;
    double best_small = std::numeric_limits<double>::infinity();
    double best_large = std::numeric_limits<double>::infinity();
    for (int round = 0; round < kRounds; ++round) {
        best_small = std::min(best_small, batch_get_context_ms(*small, kBatch));
        best_large = std::min(best_large, batch_get_context_ms(*large, kBatch));
    }
    double ratio = best_large / best_small;
    std::printf("[ GetContextScaling ] small=%.4fms/call large=%.4fms/call ratio=%.2f\n",
                best_small, best_large, ratio);
    EXPECT_LT(ratio, 2.0)
        << "get_context on a 10x-file corpus (same symbol) cost "
        << best_large << "ms/call vs " << best_small
        << "ms/call: per-request cost still scales with corpus size";

    std::error_code ec;
    std::filesystem::remove_all(small->dir, ec);
    std::filesystem::remove_all(large->dir, ec);
}

// entry_point_dependencies order must be identical across 5 fresh processes
// (abseil salt is per-process: an in-process repetition cannot catch a
// hash-order dependency — every child execs the test binary with a fixture
// dir and a pipe fd in the environment, and the parent diffs the raw JSON).
#ifndef _WIN32

namespace {

// 20 files, each with one handler-named function calling `dispatch`: all 20
// reach the target with equal 0.8 confidence, so emission order is decided
// solely by the corpus-walk order of the (hash-ordered) file map.
void write_handler_corpus(const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "dispatch.go");
        f << "package p\n\nfunc dispatch() int { return 1 }\n";
    }
    for (int i = 0; i < 20; ++i) {
        std::string n = std::to_string(i);
        if (i < 10) n = "0" + n;
        std::ofstream f(dir / ("handler_" + n + ".go"));
        f << "package p\n\nfunc handler_" + n +
             "() int { return dispatch() }\n";
    }
}

std::string run_get_context_child_body(const std::filesystem::path& dir) {
    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    if (!indexer.index_directory(dir.string())) return {};
    ContextLookupEngine engine(indexer);
    auto snap = indexer.ref_tracker().pin();
    if (!snap) return {};
    auto oid = oid_for(*snap, "dispatch");
    bool ok = false;
    auto ctx = engine.get_context(oid, ok);
    if (!ok) return {};
    return nlohmann::json(ctx_json_array(
               ctx.semantic_context.entry_point_dependencies)).dump();
}

struct GctxChildRunner {
    GctxChildRunner() {
        const char* dir = std::getenv("LCI_GCTX_CHILD_DIR");
        const char* fd = std::getenv("LCI_GCTX_CHILD_FD");
        if (dir == nullptr || fd == nullptr) return;
        int out_fd = std::atoi(fd);
        std::string text = run_get_context_child_body(dir);
        size_t off = 0;
        while (off < text.size()) {
            ssize_t n = write(out_fd, text.data() + off, text.size() - off);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        _exit(0);
    }
} g_gctx_child_runner;

std::string child_get_context_output(const std::filesystem::path& dir) {
    std::string exe = portable::executable_path().string();
    int fds[2];
    if (pipe(fds) != 0) return {};
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);  // fd number survives below via env
        char fdbuf[16];
        snprintf(fdbuf, sizeof(fdbuf), "%d", STDOUT_FILENO);
        // STDOUT_FILENO==1 only after dup2; use the fixed number.
        setenv("LCI_GCTX_CHILD_DIR", dir.string().c_str(), 1);
        setenv("LCI_GCTX_CHILD_FD", fdbuf, 1);
        char* argv[] = {exe.data(), nullptr};
        execv(exe.c_str(), argv);
        _exit(1);
    }
    close(fds[1]);
    std::string out;
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    return out;
}

}  // namespace

TEST(ContextDeterminismTest, EntryPointDependenciesOrderAcrossProcesses) {
    std::string reference;
    for (int run = 0; run < 5; ++run) {
        auto dir = lci::test::unique_temp_dir("lci_ctx_det_");
        write_handler_corpus(dir);
        std::string text = child_get_context_output(dir);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        ASSERT_FALSE(text.empty()) << "child " << run << " produced nothing";
        if (run == 0) {
            reference = text;
        } else {
            EXPECT_EQ(text, reference) << "process " << run << " diverged";
        }
    }
    auto j = nlohmann::json::parse(reference);
    ASSERT_EQ(j.size(), 20u) << j.dump();
    for (size_t i = 1; i < j.size(); ++i) {
        EXPECT_LE(j[i - 1]["entry_point_id"]["name"].get<std::string>(),
                  j[i]["entry_point_id"]["name"].get<std::string>())
            << "rows must be emitted in sorted order, not hash order";
    }
}

// All relationship ids come from the pinned snapshot: mutating the live
// tracker after pinning (dropping a caller's call edge via update_file) must
// not change the result of a second get_context on the same pin.
TEST(ContextPinnedSnapshotTest, RelationshipsReadPinnedSnapshotNotLiveTracker) {
    auto dir = lci::test::unique_temp_dir("lci_ctx_pin_");
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "a.go");
        f << "package p\n\nfunc helper() int { return 3 }\n\n"
             "func target() int {\n\treturn helper()\n}\n";
    }
    {
        std::ofstream f(dir / "b.go");
        f << "package p\n\nfunc caller() int {\n\treturn target()\n}\n";
    }
    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    ASSERT_TRUE(indexer.index_directory(dir.string()));

    ContextLookupEngine engine(indexer);
    auto snap = indexer.ref_tracker().pin();
    ASSERT_TRUE(snap != nullptr);
    auto oid = oid_for(*snap, "target");

    bool ok = false;
    auto r1 = engine.get_context(oid, ok, snap);
    ASSERT_TRUE(ok);
    ASSERT_FALSE(r1.direct_relationships.caller_functions.empty())
        << "fixture needs a resolved caller of target";
    ASSERT_FALSE(r1.direct_relationships.called_functions.empty());

    // Mutate the LIVE tracker: rewrite b.go so its call edge to target is
    // gone. The pinned snapshot must keep answering as if it had never moved.
    ASSERT_TRUE(indexer.update_file(
        (dir / "b.go").string(),
        "package p\n\nfunc caller() int {\n\treturn 1\n}\n"));

    auto r2 = engine.get_context(oid, ok, snap);
    ASSERT_TRUE(ok);
    EXPECT_EQ(r1.direct_relationships.to_json().dump(),
              r2.direct_relationships.to_json().dump())
        << "relationships read the live tracker, not the pinned snapshot";

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

#endif  // !_WIN32

// =============================================================================
// Trace relationships from existing index evidence
// (task 01M2VE7HFW5VVHXMVMT6HSCRY2)
//
// `references`, `dependencies` and `side_effects` expansions reuse existing
// index evidence: ReferenceTracker reference sites, exact-SymbolID hydration,
// and the SideEffectAnalyzer. These tests assert located source and typed
// relationship provenance, that unavailable purity is DISTINCT from pure, and
// that unknown or malformed directives are refused visibly rather than skipped.
// Related-test discovery stays a naming/caller heuristic, not full coverage.
// =============================================================================

namespace {

// True when a hydrated ref names `basename` (expansions carry the index's
// absolute path; primaries carry the manifest's relative path).
bool ref_is(const nlohmann::json& r, const std::string& basename,
            const std::string& symbol) {
    if (r.value("symbol", "") != symbol) return false;
    const std::string f = r.value("file", "");
    return f == basename ||
           (f.size() > basename.size() &&
            f.compare(f.size() - basename.size(), basename.size(), basename) ==
                0 &&
            f[f.size() - basename.size() - 1] == '/');
}

const nlohmann::json* find_ref(const nlohmann::json& j,
                               const std::string& basename,
                               const std::string& symbol) {
    if (!j.contains("refs") || !j["refs"].is_array()) return nullptr;
    for (const auto& r : j["refs"]) {
        if (ref_is(r, basename, symbol)) return &r;
    }
    return nullptr;
}

// Builds one compact ref with expansion directives.
nlohmann::json ref_of(const std::string& file, const std::string& symbol,
                      std::vector<std::string> expansions) {
    nlohmann::json x = nlohmann::json::array();
    for (auto& e : expansions) x.push_back(e);
    return nlohmann::json{{"f", file}, {"s", symbol}, {"x", x}};
}

}  // namespace

class ContextTraceFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_ctx_trace_");
        std::filesystem::create_directories(temp_dir_);
        write_file(temp_dir_ / "target.go",
                   "package p\n\nfunc Target() int { return 1 }\n");
        // Mid calls Target; CallerA and CallerB call Mid, so Target is one hop
        // from CallerA (a transitive analyzer would wrongly reach it).
        write_file(temp_dir_ / "mid.go",
                   "package p\n\nfunc Mid() int { return Target() }\n");
        write_file(temp_dir_ / "caller_a.go",
                   "package p\n\nfunc CallerA() int {\n\treturn Mid()\n}\n");
        write_file(temp_dir_ / "caller_b.go",
                   "package p\n\nfunc CallerB() int {\n\tMid()\n\treturn 0\n}\n");
        // The same name `Dup` in two files; each file's caller binds to its
        // own file's Dup by the same-file resolution rule.
        write_file(temp_dir_ / "dup_a.go",
                   "package p\n\nfunc Dup() int { return 1 }\n\n"
                   "func UseA() int { return Dup() }\n");
        write_file(temp_dir_ / "dup_b.go",
                   "package p\n\nfunc Dup() int { return 2 }\n\n"
                   "func UseB() int { return Dup() }\n");
        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());
    }
    void TearDown() override {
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
    nlohmann::json load(nlohmann::json manifest) {
        nlohmann::json params = {{"operation", "load"},
                                 {"from_string", manifest.dump()}};
        auto result = handle_context(params, *indexer_, temp_dir_.string());
        if (result.is_error) {
            return nlohmann::json{{"__error__", result.text}};
        }
        return nlohmann::json::parse(result.text);
    }
    nlohmann::json ref(const std::string& f, const std::string& s,
                       std::vector<std::string> expansions) {
        nlohmann::json x = nlohmann::json::array();
        for (auto& e : expansions) x.push_back(e);
        return nlohmann::json{{"f", f}, {"s", s}, {"x", x}};
    }
    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
};

// A `references` expansion returns the source LOCATION of each reference site
// (file + line) with the referencing line's source and a typed relationship
// (references + the reference kind), not a bare non-empty payload.
TEST_F(ContextTraceFixture, ReferencesExpansionReturnsLocatedSource) {
    auto j = load({{"r", {ref("target.go", "Target", {"references"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    const nlohmann::json* site = find_ref(j, "mid.go", "Mid");
    ASSERT_TRUE(site != nullptr)
        << "a reference site must hydrate to its enclosing symbol: " << j.dump();
    EXPECT_EQ((*site)["lines"]["start"], 3) << site->dump();
    EXPECT_EQ((*site)["lines"]["end"], 3) << site->dump();
    EXPECT_NE((*site)["source"].get<std::string>().find("Target()"),
              std::string::npos)
        << "the located reference source must contain the call site: "
        << site->dump();
    const std::string prov = (*site)["provenance"].dump();
    EXPECT_NE(prov.find("references"), std::string::npos)
        << "the relationship kind must be recorded as provenance: " << prov;
    EXPECT_NE(prov.find("call"), std::string::npos)
        << "the reference type must be recorded too: " << prov;
}

// The reference expansion must use the EXACT selected symbol: two same-name
// `Dup` functions exist, but only dup_a's Dup is called from dup_a.go. The
// other file's caller must never appear.
TEST_F(ContextTraceFixture, ReferencesResolveExactSelectedSymbolAmongDuplicates) {
    auto j = load({{"r", {ref("dup_a.go", "Dup", {"references"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_TRUE(find_ref(j, "dup_a.go", "UseA") != nullptr)
        << "dup_a's own caller must be located: " << j.dump();
    EXPECT_TRUE(find_ref(j, "dup_b.go", "UseB") == nullptr)
        << "dup_b's caller calls the OTHER Dup; it must not be attributed to "
           "the selected symbol: "
        << j.dump();
    EXPECT_EQ(j.dump().find("return 2"), std::string::npos)
        << "the other same-name definition's body must never leak: " << j.dump();
}

// A `dependencies` expansion returns the explicitly typed direct callee,
// hydrated by exact SymbolID, with a dependency provenance label.
TEST_F(ContextTraceFixture, DependenciesExpansionReturnsTypedDirectCallee) {
    auto j = load({{"r", {ref("caller_a.go", "CallerA", {"dependencies"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    const nlohmann::json* mid = find_ref(j, "mid.go", "Mid");
    ASSERT_TRUE(mid != nullptr)
        << "the direct callee must hydrate: " << j.dump();
    EXPECT_NE((*mid)["source"].get<std::string>().find("func Mid"),
              std::string::npos)
        << mid->dump();
    EXPECT_NE((*mid)["provenance"].dump().find("dependency:call"),
              std::string::npos)
        << "a direct call dependency must carry its explicit type: "
        << mid->dump();
    // Direct only: Target is one hop further and must not be pulled in.
    EXPECT_TRUE(find_ref(j, "target.go", "Target") == nullptr)
        << "dependencies must be direct, not a transitive walk: " << j.dump();
}

// A no-match expansion returns no relationship refs and no false claim; it is
// not an error and not a fabricated entry.
TEST_F(ContextTraceFixture, NoMatchReturnsNoRefsWithoutFalseClaim) {
    // CallerB is never called, so incoming references are empty.
    auto j = load({{"r", {ref("caller_b.go", "CallerB", {"references"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_TRUE(find_ref(j, "caller_b.go", "CallerB") != nullptr)
        << "the primary still hydrates: " << j.dump();
    EXPECT_EQ(j.value("expansion_errors", nlohmann::json::array()).size(), 0u)
        << "a legitimate no-match is not an error: " << j.dump();
    // No other symbol is pulled in as a fake reference.
    for (const auto& r : j["refs"]) {
        EXPECT_EQ(r.value("symbol", ""), "CallerB")
            << "no phantom reference site may be emitted: " << j.dump();
    }
    // Target is a leaf: dependencies is legitimately empty.
    auto leaf = load({{"r", {ref("target.go", "Target", {"dependencies"})}}});
    ASSERT_FALSE(leaf.contains("__error__")) << leaf.dump();
    EXPECT_EQ(leaf["refs"].size(), 1u) << leaf.dump();
    EXPECT_EQ(leaf.value("expansion_errors", nlohmann::json::array()).size(),
              0u)
        << leaf.dump();
}

// The absence of purity evidence must be DISTINCT from a pure verdict: with no
// analyzer wired, the side_effects expansion reports unavailable with a
// reason, never is_pure.
TEST_F(ContextTraceFixture, UnavailablePurityIsDistinctFromPure) {
    auto j = load({{"r", {ref("target.go", "Target", {"side_effects"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    const nlohmann::json* r = find_ref(j, "target.go", "Target");
    ASSERT_TRUE(r != nullptr) << j.dump();
    ASSERT_TRUE(r->contains("purity"))
        << "a requested side_effects expansion must serialize its state: "
        << r->dump();
    const auto& p = (*r)["purity"];
    EXPECT_FALSE(p.value("available", true))
        << "no analyzer means evidence is unavailable: " << p.dump();
    EXPECT_FALSE(p.contains("is_pure"))
        << "unavailable must never be serialized as pure: " << p.dump();
    EXPECT_NE(p.value("reason", "").find("analyzer"), std::string::npos)
        << "the unavailability reason must be named: " << p.dump();
}

// Unknown, malformed, and depth-exceeding directives are refused visibly in a
// structured expansion_errors block instead of disappearing silently.
TEST_F(ContextTraceFixture, UnsupportedDirectiveIsReportedNotSilentlySkipped) {
    auto j = load({{"r", {ref("target.go", "Target", {"bogus"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    auto errs = j.value("expansion_errors", nlohmann::json::array());
    ASSERT_FALSE(errs.empty())
        << "an unknown directive must be refused visibly: " << j.dump();
    bool named = false;
    for (const auto& e : errs) {
        if (e.value("directive", "") == "bogus") {
            named = true;
            EXPECT_NE(e.value("reason", "").find("unknown"), std::string::npos)
                << e.dump();
        }
    }
    EXPECT_TRUE(named) << j.dump();
    EXPECT_TRUE(find_ref(j, "target.go", "Target") != nullptr)
        << "a refused directive must not drop the primary: " << j.dump();
}

TEST_F(ContextTraceFixture, MalformedAndDepthExceedingDirectivesAreReported) {
    // A non-integer depth is malformed.
    auto malformed =
        load({{"r", {ref("caller_a.go", "CallerA", {"callers:abc"})}}});
    ASSERT_FALSE(malformed.contains("__error__")) << malformed.dump();
    ASSERT_FALSE(
        malformed.value("expansion_errors", nlohmann::json::array()).empty())
        << "a malformed depth must be refused: " << malformed.dump();

    // A depth on a direct-only directive exceeds what it supports.
    auto too_deep =
        load({{"r", {ref("caller_a.go", "CallerA", {"dependencies:3"})}}});
    ASSERT_FALSE(too_deep.contains("__error__")) << too_deep.dump();
    ASSERT_FALSE(
        too_deep.value("expansion_errors", nlohmann::json::array()).empty())
        << "a depth on a direct-only directive must be refused: "
        << too_deep.dump();
    EXPECT_TRUE(find_ref(too_deep, "mid.go", "Mid") == nullptr)
        << "a refused directive must not still expand: " << too_deep.dump();
}

// MCP expansion integration over the real tools/call wire: the references
// directive returns a located site end to end.
class ContextTraceWireFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_ctx_trace_wire_");
        std::filesystem::create_directories(temp_dir_);
        write_file(temp_dir_ / "target.go",
                   "package p\n\nfunc Target() int { return 1 }\n");
        write_file(temp_dir_ / "mid.go",
                   "package p\n\nfunc Mid() int { return Target() }\n");
        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());
        server_ = std::make_unique<McpServer>(config, *indexer_, nullptr);
        register_context_handlers(*server_, indexer_.get());
    }
    void TearDown() override {
        server_.reset();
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
    nlohmann::json load(nlohmann::json manifest) {
        nlohmann::json frame = {
            {"jsonrpc", "2.0"},
            {"id", 1},
            {"method", "tools/call"},
            {"params",
             {{"name", "context"},
              {"arguments",
               {{"operation", "load"}, {"from_string", manifest.dump()}}}}}};
        auto raw = server_->dispatch_wire(frame.dump());
        auto resp = nlohmann::json::parse(raw);
        if (resp.contains("result") && resp["result"].value("isError", false)) {
            return nlohmann::json{
                {"__error__",
                 resp["result"]["content"][0]["text"].get<std::string>()}};
        }
        return nlohmann::json::parse(
            resp["result"]["content"][0]["text"].get<std::string>());
    }
    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<McpServer> server_;
};

TEST_F(ContextTraceWireFixture, WireReferencesExpansionReturnsLocatedSource) {
    auto j = load({{"r",
                    {{{"f", "target.go"},
                      {"s", "Target"},
                      {"x", nlohmann::json::array({"references"})}}}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    const nlohmann::json* site = find_ref(j, "mid.go", "Mid");
    ASSERT_TRUE(site != nullptr) << j.dump();
    EXPECT_EQ((*site)["lines"]["start"], 3) << site->dump();
    EXPECT_NE((*site)["source"].get<std::string>().find("Target()"),
              std::string::npos)
        << site->dump();
}

// A wired SideEffectAnalyzer serves REAL purity evidence: a function with no
// effects is available+pure, a function calling a known I/O callee is
// available+impure with its local category, and a non-function is unavailable
// with a reason (never pure).
class ContextTracePurityFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_ctx_trace_purity_");
        std::filesystem::create_directories(temp_dir_);
        write_file(temp_dir_ / "pure.go",
                   "package p\n\n"
                   "type Widget struct{}\n\n"
                   "func Pure() int { return 1 }\n");
        // `writeFile` classifies as an I/O callee by the analyzer's existing
        // name heuristic; Impure never performs I/O itself.
        write_file(temp_dir_ / "impure.go",
                   "package p\n\nfunc writeFile() {}\n\n"
                   "func Impure() { writeFile() }\n");
        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());
        analyzer_ = std::make_unique<SideEffectAnalyzer>("generic");
        analyzer_->populate_from_index(*indexer_);
    }
    void TearDown() override {
        analyzer_.reset();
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
    nlohmann::json load(nlohmann::json manifest) {
        nlohmann::json params = {{"operation", "load"},
                                 {"from_string", manifest.dump()}};
        auto result = handle_context(params, *indexer_, temp_dir_.string(),
                                     analyzer_.get());
        if (result.is_error) {
            return nlohmann::json{{"__error__", result.text}};
        }
        return nlohmann::json::parse(result.text);
    }
    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<SideEffectAnalyzer> analyzer_;
};

TEST_F(ContextTracePurityFixture, SideEffectsExpansionReportsAvailablePurity) {
    auto j = load({{"r", {ref_of("pure.go", "Pure", {"side_effects"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    const nlohmann::json* pure = find_ref(j, "pure.go", "Pure");
    ASSERT_TRUE(pure != nullptr) << j.dump();
    ASSERT_TRUE(pure->contains("purity")) << pure->dump();
    EXPECT_TRUE((*pure)["purity"]["available"].get<bool>()) << pure->dump();
    EXPECT_TRUE((*pure)["purity"]["is_pure"].get<bool>())
        << "a no-effect function must read pure: " << pure->dump();

    auto j2 = load({{"r", {ref_of("impure.go", "Impure", {"side_effects"})}}});
    ASSERT_FALSE(j2.contains("__error__")) << j2.dump();
    const nlohmann::json* impure = find_ref(j2, "impure.go", "Impure");
    ASSERT_TRUE(impure != nullptr) << j2.dump();
    ASSERT_TRUE(impure->contains("purity")) << impure->dump();
    const auto& p = (*impure)["purity"];
    EXPECT_TRUE(p["available"].get<bool>()) << impure->dump();
    EXPECT_FALSE(p["is_pure"].get<bool>())
        << "a function whose callee is I/O must read impure: " << impure->dump();
    const std::string effects = p.value("local_effects", nlohmann::json::array())
                                    .dump();
    EXPECT_NE(effects.find("io"), std::string::npos) << impure->dump();
}

TEST_F(ContextTracePurityFixture, NonFunctionSideEffectsIsUnavailableNotPure) {
    auto j = load({{"r", {ref_of("pure.go", "Widget", {"side_effects"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    const nlohmann::json* w = find_ref(j, "pure.go", "Widget");
    ASSERT_TRUE(w != nullptr) << j.dump();
    ASSERT_TRUE(w->contains("purity")) << w->dump();
    const auto& p = (*w)["purity"];
    EXPECT_FALSE(p["available"].get<bool>()) << w->dump();
    EXPECT_FALSE(p.contains("is_pure")) << w->dump();
    EXPECT_EQ(p.value("reason", ""), "not_a_function") << w->dump();
}

// A constructor is a callable the analyzer records; its available evidence must
// not be discarded as "not a function". PHP names its constructor distinctly
// (`__construct`), so it is selectable by file+symbol without the class-name
// collision.
TEST_F(ContextTracePurityFixture, ConstructorPurityIsAvailableNotDiscarded) {
    write_file(temp_dir_ / "box.php",
               "<?php\nclass Box {\n    public function __construct() {}\n}\n");
    Config config;
    config.project.root = temp_dir_.string();
    indexer_ = std::make_unique<MasterIndex>(config);
    indexer_->index_directory(temp_dir_.string());
    analyzer_ = std::make_unique<SideEffectAnalyzer>("generic");
    analyzer_->populate_from_index(*indexer_);

    auto j = load({{"r", {ref_of("box.php", "__construct", {"side_effects"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    const nlohmann::json* c = find_ref(j, "box.php", "__construct");
    ASSERT_TRUE(c != nullptr) << j.dump();
    ASSERT_TRUE(c->contains("purity")) << c->dump();
    EXPECT_TRUE((*c)["purity"]["available"].get<bool>())
        << "a constructor with an analyzer record must serve available "
           "evidence, not 'not_a_function': "
        << c->dump();
    EXPECT_TRUE((*c)["purity"]["is_pure"].get<bool>()) << c->dump();
}

// With format=outline a symbol ref is listed rather than extracted; an
// unavailable purity block must still name WHY it is unavailable.
TEST_F(ContextTraceFixture, SideEffectsUnderOutlineIsUnavailableWithReason) {
    nlohmann::json manifest = {
        {"r", {ref("target.go", "Target", {"side_effects"})}}};
    nlohmann::json params = {{"operation", "load"},
                             {"format", "outline"},
                             {"from_string", manifest.dump()}};
    auto result = handle_context(params, *indexer_, temp_dir_.string());
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    const nlohmann::json* r = find_ref(j, "target.go", "Target");
    ASSERT_TRUE(r != nullptr) << j.dump();
    ASSERT_TRUE(r->contains("purity")) << r->dump();
    const auto& p = (*r)["purity"];
    EXPECT_FALSE(p["available"].get<bool>()) << r->dump();
    EXPECT_FALSE(p.value("reason", "").empty())
        << "an unavailable purity block must name why: " << r->dump();
}

// The `tests` expansion lists the symbols in test-attributed files (the path
// classifier's `test` attribute) that reference the target. It follows
// references, not naming conventions, so it works the same in every language.
class ContextTraceTestsFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_ctx_trace_tests_");
        std::filesystem::create_directories(temp_dir_);
        write_file(temp_dir_ / "subject.go",
                   "package p\n\nfunc Compute() int { return 1 }\n\n"
                   "func Solitary() int { return 2 }\n");
        write_file(temp_dir_ / "subject_test.go",
                   "package p\n\nfunc TestCompute() { Compute() }\n");
        write_file(temp_dir_ / "calc.py",
                   "def compute_total(xs):\n"
                   "    \"\"\"Sum the values.\"\"\"\n"
                   "    return sum(xs)\n");
        write_file(temp_dir_ / "tests" / "test_calc.py",
                   "from calc import compute_total\n\n"
                   "def test_compute_total():\n"
                   "    assert compute_total([1, 2]) == 3\n");
        Config config;
        config.project.root = temp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(temp_dir_.string());
    }
    void TearDown() override {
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
    nlohmann::json load(nlohmann::json manifest) {
        nlohmann::json params = {{"operation", "load"},
                                 {"from_string", manifest.dump()}};
        auto result = handle_context(params, *indexer_, temp_dir_.string());
        if (result.is_error) {
            return nlohmann::json{{"__error__", result.text}};
        }
        return nlohmann::json::parse(result.text);
    }
    std::filesystem::path temp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
};

TEST_F(ContextTraceTestsFixture, TestsExpansionFindsGoTestByReference) {
    auto j = load({{"r", {ref_of("subject.go", "Compute", {"tests"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    const nlohmann::json* t = find_ref(j, "subject_test.go", "TestCompute");
    ASSERT_TRUE(t != nullptr)
        << "a test-file caller must be found by reference: " << j.dump();
    EXPECT_NE((*t)["source"].get<std::string>().find("Compute()"),
              std::string::npos)
        << t->dump();
}

// A pytest function is not named Test<Name>; the reference finds it anyway.
TEST_F(ContextTraceTestsFixture, TestsExpansionFindsPythonTestByReference) {
    auto j = load({{"r", {ref_of("calc.py", "compute_total", {"tests"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_TRUE(find_ref(j, "tests/test_calc.py", "test_compute_total") !=
                nullptr)
        << "a test-file caller must be found by reference: " << j.dump();
}

// `doc` returns the documentation in the language's own form: a Python
// docstring, which a scan for comment lines cannot see.
TEST_F(ContextTraceTestsFixture, DocExpansionReturnsPythonDocstring) {
    auto j = load({{"r", {ref_of("calc.py", "compute_total", {"doc"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    const nlohmann::json* r = find_ref(j, "calc.py", "compute_total");
    ASSERT_TRUE(r != nullptr) << j.dump();
    EXPECT_EQ((*r)["source"].get<std::string>(), "\"\"\"Sum the values.\"\"\"")
        << r->dump();
}

// A symbol without documentation yields an empty doc, not its whole body.
TEST_F(ContextTraceTestsFixture, DocExpansionWithoutDocumentationIsEmpty) {
    auto j = load({{"r", {ref_of("subject.go", "Solitary", {"doc"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    const nlohmann::json* r = find_ref(j, "subject.go", "Solitary");
    ASSERT_TRUE(r != nullptr) << j.dump();
    EXPECT_EQ(r->value("source", "<absent>"), "") << r->dump();
}

TEST_F(ContextTraceTestsFixture, TestsExpansionNoMatchIsEmptyNotFabricated) {
    // Nothing in a test file references Solitary: the expansion is empty, is not
    // an error, and must not fabricate a match.
    auto j = load({{"r", {ref_of("subject.go", "Solitary", {"tests"})}}});
    ASSERT_FALSE(j.contains("__error__")) << j.dump();
    EXPECT_TRUE(find_ref(j, "subject_test.go", "TestCompute") == nullptr)
        << "an unrelated test must not be attributed: " << j.dump();
    EXPECT_EQ(j.value("expansion_errors", nlohmann::json::array()).size(), 0u)
        << "a legitimate no-match is not an error: " << j.dump();
    for (const auto& r : j["refs"]) {
        EXPECT_EQ(r.value("symbol", ""), "Solitary")
            << "no phantom test ref may be emitted: " << j.dump();
    }
}

// The directive validator is a pure function over the directive string; each
// refusal names the reason.
TEST(ParseExpansionDirective, ValidationRejectsUnknownMalformedAndDeep) {
    EXPECT_TRUE(expansion_directive_error("bogus").find("unknown") !=
                std::string::npos);
    EXPECT_TRUE(expansion_directive_error("").find("empty") !=
                std::string::npos);
    EXPECT_TRUE(expansion_directive_error(":2").find("no type") !=
                std::string::npos);
    EXPECT_TRUE(expansion_directive_error("callers:abc").find("not a positive") !=
                std::string::npos);
    EXPECT_TRUE(expansion_directive_error("callers:").find("empty depth") !=
                std::string::npos);
    EXPECT_TRUE(expansion_directive_error("callers:0").find("not a positive") !=
                std::string::npos);
    EXPECT_TRUE(expansion_directive_error("callers:2147483648")
                    .find("exceeds") != std::string::npos);
    EXPECT_TRUE(expansion_directive_error("signature:2").find("does not support") !=
                std::string::npos);
    EXPECT_TRUE(expansion_directive_error("dependencies:3").find("direct-only") !=
                std::string::npos);
}

TEST(ParseExpansionDirective, ValidationAcceptsSupportedDirectives) {
    for (const char* d :
         {"callers", "callers:3", "callees:1", "references", "dependencies",
          "implementations", "interface", "siblings", "tests", "doc",
          "signature", "side_effects"}) {
        EXPECT_TRUE(expansion_directive_error(d).empty())
            << d << ": " << expansion_directive_error(d);
    }
}

}  // namespace
}  // namespace mcp
}  // namespace lci
