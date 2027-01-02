#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/core/reference_tracker.h>
#include <lci/idcodec.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/handlers_explore.h>
#include <lci/mcp/handlers_index.h>
#include <lci/mcp/server.h>
#include <lci/symbol.h>

#include <nlohmann/json.hpp>

#include "test_git.h"
#include "unique_temp.h"

#include <filesystem>
#include <fstream>
#include <string>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <cstdlib>
#include <limits>
#include <new>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace lci {
namespace mcp {
namespace {

// =============================================================================
// Test fixture with a populated index
// =============================================================================

class ExploreIndexTestFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        // Create temp directory with test source files
        tmp_dir_ = lci::test::unique_temp_dir("lci_explore_index_test_");
        std::filesystem::remove_all(tmp_dir_);
        std::filesystem::create_directories(tmp_dir_);

        write_file("main.go",
                   "package main\n"
                   "\n"
                   "import \"fmt\"\n"
                   "\n"
                   "// HandleRequest processes incoming HTTP requests.\n"
                   "func HandleRequest(method string, path string) string {\n"
                   "    result := processPath(path)\n"
                   "    return fmt.Sprintf(\"%s: %s\", method, result)\n"
                   "}\n"
                   "\n"
                   "func processPath(path string) string {\n"
                   "    return path\n"
                   "}\n"
                   "\n"
                   "type Server struct {\n"
                   "    Port int\n"
                   "    Host string\n"
                   "}\n"
                   "\n"
                   "func (s *Server) Start() error {\n"
                   "    return nil\n"
                   "}\n"
                   "\n"
                   "var MaxConnections = 100\n");

        write_file("util.go",
                   "package main\n"
                   "\n"
                   "func helperFunc(input string) string {\n"
                   "    return input\n"
                   "}\n"
                   "\n"
                   "type Config struct {\n"
                   "    Timeout int\n"
                   "}\n");

        Config config;
        config.project.root = tmp_dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(tmp_dir_.string());
    }

    void TearDown() override {
        indexer_.reset();
        std::filesystem::remove_all(tmp_dir_);
    }

    void write_file(const std::string& name, const std::string& content) {
        auto path = tmp_dir_ / name;
        std::ofstream out(path);
        out << content;
    }

    std::filesystem::path tmp_dir_;
    std::unique_ptr<MasterIndex> indexer_;
};

// =============================================================================
// list_symbols tests
// =============================================================================

// kind defaults to "all" — a bare call lists every symbol instead of
// bouncing agents off a required-param error (benchmark traces showed
// agents retrying exactly this shape).
TEST_F(ExploreIndexTestFixture, ListSymbolsDefaultsToAllKinds) {
    nlohmann::json params = nlohmann::json::object();
    auto result = handle_list_symbols(params, *indexer_);
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    EXPECT_GT(j["total"].get<int>(), 0);
}

// Minified code puts many functions of one name on one line, so name, file and
// line are all equal. Every sort key must still give one order: by column.
// 40 per file, because std::sort keeps equal elements in place in short ranges
// (16 in libstdc++) and a smaller case would pass without the tiebreak.
TEST_F(ExploreIndexTestFixture, ListSymbolsOrdersSameNameOnOneLineByColumn) {
    constexpr int kFiles = 4;
    constexpr int kPerFile = 40;
    std::string line;
    for (int i = 0; i < kPerFile; ++i) line += "function $(){} ";
    for (int f = 0; f < kFiles; ++f) {
        write_file("min" + std::to_string(f) + ".js", line + "\n");
    }

    std::vector<std::pair<std::string, int>> expected;
    for (int f = 0; f < kFiles; ++f) {
        for (int i = 0; i < kPerFile; ++i) {
            expected.emplace_back("min" + std::to_string(f) + ".js", i);
        }
    }

    for (int run = 0; run < 5; ++run) {
        Config config;
        config.project.root = tmp_dir_.string();
        MasterIndex indexer(config);
        indexer.index_directory(tmp_dir_.string());
        auto snap = indexer.ref_tracker().pin();

        for (const char* sort :
             {"name", "complexity", "refs", "params", "line"}) {
            SCOPED_TRACE(std::string(sort) + ", index " + std::to_string(run));
            auto result = handle_list_symbols(
                {{"file", "*.js"}, {"sort", sort}, {"max", 500}}, indexer);
            ASSERT_FALSE(result.is_error) << result.text;
            const auto answer = nlohmann::json::parse(result.text);

            // The row has no column, so read it through the object id.
            std::vector<std::pair<std::string, int>> got;
            for (const auto& row : answer["symbols"]) {
                const auto id =
                    decode_symbol_id(row["object_id"].get<std::string>());
                ASSERT_TRUE(id.has_value());
                const auto sym = snap->get_enhanced_symbol(*id);
                ASSERT_TRUE(sym);
                got.emplace_back(row["file"].get<std::string>(),
                                 sym->symbol.column / 15);
            }
            EXPECT_EQ(got, expected);
        }
    }
}

// Full pagination-edge coverage (shared semantics in lci/pagination.h).
// Windows must tile the result set exactly: no overlap, no gap, has_more
// exact at every boundary, and degenerate inputs (max=0, offset past end,
// negative offset) resolve to the documented normalization.
TEST_F(ExploreIndexTestFixture, ListSymbolsPaginationEdges) {
    auto call = [&](nlohmann::json params) {
        auto result = handle_list_symbols(params, *indexer_);
        EXPECT_FALSE(result.is_error) << result.text;
        return nlohmann::json::parse(result.text);
    };

    const auto all = call({{"max", 500}});
    const int total = all["total"].get<int>();
    ASSERT_GT(total, 2) << "fixture must hold enough symbols to paginate";
    ASSERT_EQ(all["showing"].get<int>(), total);
    EXPECT_FALSE(all["has_more"].get<bool>());

    // max=0 means "unset" -> default window (50), NOT a one-element page.
    const auto zero_max = call({{"max", 0}});
    EXPECT_EQ(zero_max["showing"].get<int>(), std::min(total, 50));

    // Negative offset normalizes to 0 -- identical to the first page.
    const auto neg_off = call({{"max", 2}, {"offset", -7}});
    EXPECT_EQ(neg_off["showing"].get<int>(), 2);
    EXPECT_EQ(neg_off["symbols"][0], all["symbols"][0]);
    EXPECT_TRUE(neg_off["has_more"].get<bool>());

    // Walk the whole set in windows of 2: exact tiling, has_more flips
    // false exactly on the window that exhausts the set.
    std::vector<nlohmann::json> seen;
    for (int offset = 0; offset < total;) {
        auto page = call({{"max", 2}, {"offset", offset}});
        EXPECT_EQ(page["total"].get<int>(), total);
        const int shown = page["showing"].get<int>();
        ASSERT_GT(shown, 0);
        ASSERT_LE(shown, 2);
        for (const auto& s : page["symbols"]) seen.push_back(s);
        offset += shown;
        EXPECT_EQ(page["has_more"].get<bool>(), offset < total)
            << "offset now " << offset << " of " << total;
    }
    ASSERT_EQ(static_cast<int>(seen.size()), total);
    for (int i = 0; i < total; ++i) {
        EXPECT_EQ(seen[i], all["symbols"][i]) << "window tiling broke at "
                                              << i;
    }

    // Offset exactly at / past the end: empty page, has_more false.
    for (int offset : {total, total + 5}) {
        auto page = call({{"max", 2}, {"offset", offset}});
        EXPECT_EQ(page["showing"].get<int>(), 0);
        EXPECT_TRUE(page["symbols"].empty());
        EXPECT_FALSE(page["has_more"].get<bool>());
    }
}

TEST_F(ExploreIndexTestFixture, ListSymbolsFunctions) {
    nlohmann::json params = nlohmann::json::object();
    params["kind"] = "func";
    auto result = handle_list_symbols(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("symbols"));
    EXPECT_TRUE(j.contains("total"));
    EXPECT_TRUE(j.contains("showing"));
    EXPECT_TRUE(j.contains("has_more"));

    // Functions may or may not be found depending on Go parser availability
    EXPECT_GE(j["total"].get<int>(), 0);
}

TEST_F(ExploreIndexTestFixture, ListSymbolsAll) {
    nlohmann::json params = nlohmann::json::object();
    params["kind"] = "all";
    auto result = handle_list_symbols(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_GE(j["total"].get<int>(), 0);
}

TEST_F(ExploreIndexTestFixture, ListSymbolsPagination) {
    nlohmann::json params;
    params["kind"] = "all";
    params["max"] = 2;
    params["offset"] = 0;
    auto result = handle_list_symbols(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_LE(j["showing"].get<int>(), 2);

    int total = j["total"].get<int>();
    if (total > 2) {
        EXPECT_TRUE(j["has_more"].get<bool>());

        // Page 2
        params["offset"] = 2;
        auto r2 = handle_list_symbols(params, *indexer_);
        auto j2 = nlohmann::json::parse(r2.text);
        EXPECT_GE(j2["showing"].get<int>(), 0);
    }
}

TEST_F(ExploreIndexTestFixture, ListSymbolsWithNameFilter) {
    nlohmann::json params;
    params["kind"] = "func";
    params["name"] = "Handle";
    auto result = handle_list_symbols(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    for (const auto& sym : j["symbols"]) {
        auto name = sym["name"].get<std::string>();
        // Case-insensitive substring
        std::string lower_name = name;
        std::transform(lower_name.begin(), lower_name.end(),
                       lower_name.begin(), ::tolower);
        EXPECT_TRUE(lower_name.find("handle") != std::string::npos);
    }
}

TEST_F(ExploreIndexTestFixture, ListSymbolsSortByName) {
    nlohmann::json params;
    params["kind"] = "all";
    params["sort"] = "name";
    auto result = handle_list_symbols(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    auto& syms = j["symbols"];
    for (size_t i = 1; i < syms.size(); ++i) {
        EXPECT_LE(syms[i - 1]["name"].get<std::string>(),
                  syms[i]["name"].get<std::string>());
    }
}

TEST_F(ExploreIndexTestFixture, ListSymbolsIncludeAll) {
    nlohmann::json params;
    params["kind"] = "func";
    params["include"] = "all";
    auto result = handle_list_symbols(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    if (!j["symbols"].empty()) {
        auto& first = j["symbols"][0];
        // "all" includes ids and signature
        EXPECT_TRUE(first.contains("object_id"));
    }
}

TEST_F(ExploreIndexTestFixture, ListSymbolsMaxClamped) {
    nlohmann::json params;
    params["kind"] = "all";
    params["max"] = 9999;
    auto result = handle_list_symbols(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_LE(j["showing"].get<int>(), 500);
}

// Pins the exact filter semantics of list_symbols so the hoisted-filter
// refactor (params read once, allocation-free compares) cannot drift the
// result set: each case asserts the full name multiset, not a count.
TEST_F(ExploreIndexTestFixture, ListSymbolsFilterSemanticsPinned) {
    auto names_of = [&](const nlohmann::json& params) {
        auto result = handle_list_symbols(params, *indexer_);
        EXPECT_FALSE(result.is_error) << result.text;
        auto j = nlohmann::json::parse(result.text);
        std::vector<std::string> names;
        for (const auto& s : j["symbols"]) {
            names.push_back(s["name"].get<std::string>());
        }
        std::sort(names.begin(), names.end());
        return names;
    };

    // Case-insensitive substring on name.
    EXPECT_EQ(names_of({{"kind", "all"}, {"name", "handle"}, {"max", 500}}),
              (std::vector<std::string>{"HandleRequest"}));
    EXPECT_EQ(names_of({{"kind", "all"}, {"name", "PATH"}, {"max", 500}}),
              (std::vector<std::string>{"processPath"}));

    // Receiver filter: case-insensitive equality on the receiver type.
    EXPECT_EQ(
        names_of({{"kind", "all"}, {"receiver", "server"}, {"max", 500}}),
        (std::vector<std::string>{"Start"}));
    EXPECT_EQ(
        names_of({{"kind", "all"}, {"receiver", "nosuch"}, {"max", 500}}),
        (std::vector<std::string>{}));

    // Exported visibility filter, both directions.
    EXPECT_EQ(names_of({{"kind", "var"}, {"exported", true}, {"max", 500}}),
              (std::vector<std::string>{"MaxConnections"}));
    auto unexported_funcs =
        names_of({{"kind", "func"}, {"exported", false}, {"max", 500}});
    EXPECT_EQ(unexported_funcs,
              (std::vector<std::string>{"helperFunc", "processPath"}));

    // Parameter-count filter.
    EXPECT_EQ(names_of({{"kind", "func"}, {"min_params", 2}, {"max", 500}}),
              (std::vector<std::string>{"HandleRequest"}));

    // Flag filter: no symbol in this fixture carries the method flag
    // (the Go extractor records receivers via receiver_type, not
    // function_flags) — pin the observed empty result so the refactor
    // cannot silently change flag semantics either.
    EXPECT_EQ(
        names_of({{"kind", "func"}, {"flags", "method"}, {"max", 500}}),
        (std::vector<std::string>{}));

    // Combined filters intersect.
    EXPECT_EQ(names_of({{"kind", "func"},
                        {"name", "o"},
                        {"exported", false},
                        {"max", 500}}),
              (std::vector<std::string>{"processPath"}));
}

// =============================================================================
// inspect_symbol tests
// =============================================================================

TEST_F(ExploreIndexTestFixture, InspectSymbolRequiresNameOrId) {
    nlohmann::json params = nlohmann::json::object();
    auto result = handle_inspect_symbol(params, *indexer_);
    EXPECT_TRUE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j["error"].get<std::string>().find("name") !=
                std::string::npos);
}

TEST_F(ExploreIndexTestFixture, InspectSymbolByName) {
    nlohmann::json params;
    params["name"] = "HandleRequest";
    auto result = handle_inspect_symbol(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("symbols"));
    EXPECT_TRUE(j.contains("count"));

    // If the symbol was found, verify structure
    if (j["count"].get<int>() > 0) {
        auto& first = j["symbols"][0];
        EXPECT_EQ(first["name"].get<std::string>(), "HandleRequest");
        EXPECT_TRUE(first.contains("object_id"));
        EXPECT_TRUE(first.contains("type"));
        EXPECT_TRUE(first.contains("file"));
        EXPECT_TRUE(first.contains("line"));
        EXPECT_TRUE(first.contains("tags"));
        EXPECT_TRUE(first.contains("signature"));
        // What was not asked for is not there, but its size is said.
        EXPECT_FALSE(first.contains("is_exported"));
        EXPECT_FALSE(first.contains("body"));
        EXPECT_GT(j["costs"].value("meta", 0), 0);
        EXPECT_GT(j["costs"].value("body", 0), 0);
        EXPECT_FALSE(j["costs"].contains("name"));
    }
}

TEST_F(ExploreIndexTestFixture, InspectSymbolNotFound) {
    nlohmann::json params;
    params["name"] = "NonExistentSymbol99";
    auto result = handle_inspect_symbol(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j["count"].get<int>(), 0);
}

TEST_F(ExploreIndexTestFixture, InspectSymbolWithTypeFilter) {
    nlohmann::json params;
    params["name"] = "Server";
    params["type"] = "struct";
    auto result = handle_inspect_symbol(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    for (const auto& sym : j["symbols"]) {
        EXPECT_EQ(sym["type"].get<std::string>(), "struct");
    }
}

// =============================================================================
// browse_file tests
// =============================================================================

TEST_F(ExploreIndexTestFixture, BrowseFileRequiresFileOrId) {
    nlohmann::json params = nlohmann::json::object();
    auto result = handle_browse_file(params, *indexer_);
    EXPECT_TRUE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j["error"].get<std::string>().find("file") !=
                std::string::npos);
}

TEST_F(ExploreIndexTestFixture, BrowseFileByName) {
    nlohmann::json params;
    params["file"] = "main.go";
    auto result = handle_browse_file(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("file"));
    EXPECT_TRUE(j.contains("symbols"));
    EXPECT_TRUE(j.contains("total"));
    EXPECT_TRUE(j["file"].contains("path"));
    EXPECT_TRUE(j["file"].contains("file_id"));
    EXPECT_TRUE(j["file"].contains("language"));
    EXPECT_EQ(j["file"]["language"].get<std::string>(), "go");
}

TEST_F(ExploreIndexTestFixture, BrowseFileNotFound) {
    // A lookup miss is a definitive negative answer, not a tool error
    // (matches the inspect_symbol not-found shape): found=false + hint.
    nlohmann::json params;
    params["file"] = "nonexistent_file.go";
    auto result = handle_browse_file(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j.value("found", true), false);
    EXPECT_NE(j.value("reason", std::string()).find("not found"),
              std::string::npos);
    EXPECT_NE(j.value("hint", std::string()).find("find_files"),
              std::string::npos);
}

TEST_F(ExploreIndexTestFixture, BrowseFileWithKindFilter) {
    nlohmann::json params;
    params["file"] = "main.go";
    params["kind"] = "func";
    auto result = handle_browse_file(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    for (const auto& sym : j["symbols"]) {
        auto type = sym["type"].get<std::string>();
        EXPECT_TRUE(type == "function" || type == "method");
    }
}

TEST_F(ExploreIndexTestFixture, BrowseFileKindTypeIncludesStructs) {
    nlohmann::json params;
    params["file"] = "main.go";
    params["kind"] = "type";
    params["exported"] = true;
    auto result = handle_browse_file(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    ASSERT_EQ(j["total"].get<int>(), 1);
    ASSERT_EQ(j["symbols"].size(), 1);
    EXPECT_EQ(j["symbols"][0]["name"].get<std::string>(), "Server");
    EXPECT_EQ(j["symbols"][0]["type"].get<std::string>(), "struct");
    ASSERT_TRUE(j.contains("hint"));
    EXPECT_NE(j["hint"].get<std::string>().find("answer from this response"),
              std::string::npos);
}

TEST_F(ExploreIndexTestFixture, BrowseFileWithStats) {
    nlohmann::json params;
    params["file"] = "main.go";
    params["show_stats"] = true;
    auto result = handle_browse_file(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("stats"));
    EXPECT_TRUE(j["stats"].contains("symbol_count"));
    EXPECT_TRUE(j["stats"].contains("function_count"));
    EXPECT_TRUE(j["stats"].contains("type_count"));
    EXPECT_TRUE(j["stats"].contains("exported_count"));
}

TEST_F(ExploreIndexTestFixture, BrowseFileSortByName) {
    nlohmann::json params;
    params["file"] = "main.go";
    params["sort"] = "name";
    auto result = handle_browse_file(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    auto& syms = j["symbols"];
    for (size_t i = 1; i < syms.size(); ++i) {
        EXPECT_LE(syms[i - 1]["name"].get<std::string>(),
                  syms[i]["name"].get<std::string>());
    }
}

// =============================================================================
// browse_file basename determinism
// =============================================================================

#ifndef _WIN32
// POSIX fork() only: Windows has no fork, so the cross-process hash-salt
// determinism check runs on the POSIX legs (same convention as git_test.cpp).
// Runs browse_file for "util.go" against a two-candidate corpus in a fresh
// child process (fresh absl hash salt -> fresh get_all_file_ids order) and
// returns the raw response text. Returns empty on child failure.
// Indexes `root` in a fresh child process (fresh absl hash salt -> fresh
// get_all_file_ids order), runs `handler` and returns its response text.
// Empty on child failure.
static std::string run_handler_in_child(
    const std::string& root,
    const std::function<std::string(MasterIndex&)>& handler) {
    int fds[2];
    if (pipe(fds) != 0) return {};
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        Config config;
        config.project.root = root;
        MasterIndex indexer(config);
        if (!indexer.index_directory(root)) _exit(1);
        const std::string text = handler(indexer);
        size_t off = 0;
        while (off < text.size()) {
            ssize_t n = write(fds[1], text.data() + off, text.size() - off);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        _exit(0);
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

static std::string run_browse_ambiguous_in_child(const std::string& root) {
    return run_handler_in_child(root, [](MasterIndex& indexer) {
        nlohmann::json params = {{"file", "util.go"}};
        return handle_browse_file(params, indexer).text;
    });
}

// Karpathy #4 (determinism): a bare basename matching two files must resolve
// to the lexicographically smallest relative path with an explicit
// `ambiguous` list — identically in every process. The pre-fix code broke at
// the first hit in get_all_file_ids() hash order, so the answer depended on
// the per-process hash salt.
TEST(BrowseFileDeterminismTest, AmbiguousBasenameResolvesSmallestPath) {
    auto dir = lci::test::unique_temp_dir("lci_browse_ambig_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir / "zeta");
    std::filesystem::create_directories(dir / "alpha");
    const char* src = "package p\n\nfunc helper() int { return 1 }\n";
    {
        std::ofstream f(dir / "zeta" / "util.go");
        f << src;
    }
    {
        std::ofstream f(dir / "alpha" / "util.go");
        f << src;
    }

    std::string reference;
    for (int run = 0; run < 5; ++run) {
        std::string text = run_browse_ambiguous_in_child(dir.string());
        ASSERT_FALSE(text.empty()) << "child process produced no output";
        if (run == 0) {
            reference = text;
        } else {
            EXPECT_EQ(text, reference) << "run " << run << " diverged";
        }
    }

    auto j = nlohmann::json::parse(reference);
    EXPECT_EQ(j["file"]["path"].get<std::string>(), "alpha/util.go");
    ASSERT_TRUE(j.contains("ambiguous")) << j.dump();
    std::vector<std::string> ambig;
    for (const auto& p : j["ambiguous"]) ambig.push_back(p.get<std::string>());
    EXPECT_EQ(ambig, (std::vector<std::string>{"alpha/util.go",
                                               "zeta/util.go"}));

    std::filesystem::remove_all(dir);
}

// browse_file listed EVERY candidate in `ambiguous`, so a broad basename or
// glob over a large repo answered with a list as long as the repo.
TEST(BrowseFileDeterminismTest, AmbiguousListIsCappedWithItsTotal) {
    auto dir = lci::test::unique_temp_dir("lci_browse_ambig_cap_test_");
    std::filesystem::remove_all(dir);
    const char* src = "package p\n\nfunc helper() int { return 1 }\n";
    for (int i = 0; i < 30; ++i) {
        char name[8];
        std::snprintf(name, sizeof(name), "d%02d", i);
        std::filesystem::create_directories(dir / name);
        std::ofstream(dir / name / "util.go") << src;
    }
    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    ASSERT_TRUE(indexer.index_directory(dir.string()));
    auto result = handle_browse_file({{"file", "util.go"}}, indexer);
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j["file"]["path"].get<std::string>(), "d00/util.go");
    ASSERT_TRUE(j.contains("ambiguous")) << j.dump();
    ASSERT_EQ(j["ambiguous"].size(), 20u);
    EXPECT_EQ(j["ambiguous"][0].get<std::string>(), "d00/util.go");
    EXPECT_EQ(j["ambiguous"][19].get<std::string>(), "d19/util.go");
    EXPECT_EQ(j.value("ambiguous_total", -1), 30);
    std::filesystem::remove_all(dir);
}

// debug_info mode=references sorted on incoming count alone, so among
// tied symbols the max_results cut kept whichever came first in hash
// order — a different top list per process.
TEST(DebugInfoDeterminismTest, ReferencesTopListStableAcrossProcesses) {
    auto dir = lci::test::unique_temp_dir("lci_debug_refs_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    std::string caller = "package p\n\nfunc caller() {\n";
    for (int i = 0; i < 20; ++i) {
        char name[16];
        std::snprintf(name, sizeof(name), "f%02d", i);
        std::ofstream(dir / (std::string(name) + ".go"))
            << "package p\n\nfunc Fn" << name << "() {}\n";
        caller += std::string("\tFn") + name + "()\n";
    }
    caller += "}\n";
    std::ofstream(dir / "zz_caller.go") << caller;

    std::string reference;
    for (int run = 0; run < 5; ++run) {
        std::string text =
            run_handler_in_child(dir.string(), [](MasterIndex& indexer) {
                nlohmann::json params = {{"mode", "references"},
                                         {"max_results", 3}};
                // Compare the ranked list only: the envelope carries a
                // timestamp that differs per run by design.
                auto j = nlohmann::json::parse(
                    handle_debug_info(params, indexer).text);
                return j["top_referenced_symbols"].dump();
            });
        ASSERT_FALSE(text.empty()) << "child process produced no output";
        if (run == 0) {
            reference = text;
        } else {
            EXPECT_EQ(text, reference) << "run " << run << " diverged";
        }
    }
    auto top = nlohmann::json::parse(reference);
    std::vector<std::string> names;
    for (const auto& item : top) {
        names.push_back(item["symbol_name"].get<std::string>());
    }
    EXPECT_EQ(names, (std::vector<std::string>{"Fnf00", "Fnf01", "Fnf02"}))
        << reference;
    std::filesystem::remove_all(dir);
}
#endif  // !_WIN32

// A `file` filter carrying a wildcard must actually glob. Before this,
// path_matches_glob only did equality / basename / suffix, so
// `file="svc/*.go"` matched nothing: list_symbols answered an empty list
// and browse_file answered found=false, both silently (karpathy #6). The
// contract pinned here is wildcard_match's, the one find_files already
// ships (src/mcp/handlers_find_files.cpp): '*' matches any run of
// characters INCLUDING '/', '?' matches exactly one.
class ExploreGlobFilterTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = lci::test::unique_temp_dir("lci_explore_glob_test_");
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_ / "svc" / "deep");
        std::filesystem::create_directories(dir_ / "other");
        write(dir_ / "svc" / "alpha.go",
              "package svc\n\nfunc AlphaOne() int { return 1 }\n");
        write(dir_ / "svc" / "beta.go",
              "package svc\n\nfunc BetaOne() int { return 2 }\n");
        write(dir_ / "svc" / "deep" / "nested.go",
              "package deep\n\nfunc NestedOne() int { return 3 }\n");
        write(dir_ / "other" / "gamma.go",
              "package other\n\nfunc GammaOne() int { return 4 }\n");

        Config config;
        config.project.root = dir_.string();
        indexer_ = std::make_unique<MasterIndex>(config);
        indexer_->index_directory(dir_.string());
    }

    void TearDown() override {
        indexer_.reset();
        std::filesystem::remove_all(dir_);
    }

    static void write(const std::filesystem::path& p,
                      const std::string& content) {
        std::ofstream out(p);
        out << content;
    }

    std::vector<std::string> list_names(const std::string& file_filter) {
        nlohmann::json params;
        params["file"] = file_filter;
        params["kind"] = "all";
        params["max"] = 200;
        auto result = handle_list_symbols(params, *indexer_);
        EXPECT_FALSE(result.is_error) << result.text;
        auto j = nlohmann::json::parse(result.text);
        std::vector<std::string> names;
        for (const auto& s : j["symbols"]) {
            names.push_back(s["name"].get<std::string>());
        }
        std::sort(names.begin(), names.end());
        return names;
    }

    std::filesystem::path dir_;
    std::unique_ptr<MasterIndex> indexer_;
};

TEST_F(ExploreGlobFilterTest, ListSymbolsGlobMatchesEveryFileInDirectory) {
    auto names = list_names("svc/*.go");
    // '*' spans '/', so the nested file is in scope too — that is
    // wildcard_match's shipped contract, not an invention here.
    EXPECT_NE(std::find(names.begin(), names.end(), "AlphaOne"), names.end())
        << ::testing::PrintToString(names);
    EXPECT_NE(std::find(names.begin(), names.end(), "BetaOne"), names.end())
        << ::testing::PrintToString(names);
    EXPECT_NE(std::find(names.begin(), names.end(), "NestedOne"), names.end())
        << ::testing::PrintToString(names);
    // Non-matching directory contributes nothing.
    EXPECT_EQ(std::find(names.begin(), names.end(), "GammaOne"), names.end())
        << ::testing::PrintToString(names);
}

TEST_F(ExploreGlobFilterTest, ListSymbolsQuestionMarkMatchesOneCharacter) {
    auto names = list_names("svc/?lpha.go");
    EXPECT_EQ(names, (std::vector<std::string>{"AlphaOne"}));
}

TEST_F(ExploreGlobFilterTest, ListSymbolsPlainNameKeepsBasenameBehaviour) {
    auto names = list_names("alpha.go");
    EXPECT_EQ(names, (std::vector<std::string>{"AlphaOne"}));
}

TEST_F(ExploreGlobFilterTest, BrowseFileResolvesAGlob) {
    nlohmann::json params;
    params["file"] = "svc/al*.go";
    auto result = handle_browse_file(params, *indexer_);
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    ASSERT_TRUE(j.contains("file")) << j.dump();
    EXPECT_EQ(j["file"]["path"].get<std::string>(), "svc/alpha.go");
}

// Unread params must not sit in the schema as silent no-ops: a param the
// handler never reads (browse_file show_imports, inspect_symbol max_depth)
// is removed from the schema, and the server's unknown-param guard then
// rejects it loudly (karpathy #6) instead of accepting and ignoring it.
TEST_F(ExploreIndexTestFixture, UnreadParamsRejectedByUnknownParamGuard) {
    Config config;
    config.project.root = tmp_dir_.string();
    McpServer server(config, *indexer_, nullptr);
    register_explore_handlers(server, indexer_.get());

    auto call = [&](const std::string& tool, const nlohmann::json& args) {
        nlohmann::json req = {{"jsonrpc", "2.0"},
                              {"id", 1},
                              {"method", "tools/call"},
                              {"params",
                               {{"name", tool}, {"arguments", args}}}};
        return nlohmann::json::parse(server.dispatch_wire(req.dump()));
    };

    auto expect_unknown_param = [&](const nlohmann::json& resp,
                                    const std::string& param) {
        ASSERT_TRUE(resp.contains("result")) << resp.dump();
        ASSERT_TRUE(resp["result"].value("isError", false)) << resp.dump();
        const auto text =
            resp["result"]["content"][0]["text"].get<std::string>();
        EXPECT_NE(text.find("unknown parameter"), std::string::npos) << text;
        EXPECT_NE(text.find(param), std::string::npos) << text;
    };

    expect_unknown_param(
        call("browse_file", {{"file", "main.go"}, {"show_imports", true}}),
        "show_imports");
    expect_unknown_param(
        call("inspect_symbol", {{"name", "Server"}, {"max_depth", 2}}),
        "max_depth");
}

// =============================================================================
// index_stats tests
// =============================================================================

TEST_F(ExploreIndexTestFixture, IndexStatsSummary) {
    nlohmann::json params;
    params["mode"] = "summary";
    auto result = handle_index_stats(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j["status"].get<std::string>(), "ready");
    EXPECT_TRUE(j["server_ready"].get<bool>());
    EXPECT_TRUE(j.contains("file_count"));
    EXPECT_TRUE(j.contains("symbol_count"));
    EXPECT_TRUE(j.contains("reference_count"));
    EXPECT_TRUE(j.contains("index_time_ms"));
    EXPECT_GE(j["file_count"].get<int>(), 2);
}

TEST_F(ExploreIndexTestFixture, IndexStatsDefault) {
    nlohmann::json params = nlohmann::json::object();
    auto result = handle_index_stats(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("status"));
}

TEST_F(ExploreIndexTestFixture, IndexStatsDetailed) {
    nlohmann::json params;
    params["mode"] = "detailed";
    auto result = handle_index_stats(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("component_health"));
    EXPECT_TRUE(j.contains("memory_usage"));
}

TEST_F(ExploreIndexTestFixture, IndexStatsHealth) {
    nlohmann::json params;
    params["mode"] = "health";
    auto result = handle_index_stats(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("component_health"));
    auto& health = j["component_health"];
    EXPECT_TRUE(health.contains("symbol_index_ready"));
    EXPECT_TRUE(health.contains("ref_tracker_ready"));
}

TEST_F(ExploreIndexTestFixture, IndexStatsWithComponents) {
    nlohmann::json params;
    params["include_components"] = true;
    auto result = handle_index_stats(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("component_health"));
}

TEST_F(ExploreIndexTestFixture, IndexStatsRejectsUnknownMode) {
    auto result = handle_index_stats({{"mode", "bogus"}}, *indexer_);
    ASSERT_TRUE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("bogus"), std::string::npos) << result.text;
}

TEST_F(ExploreIndexTestFixture, IndexStatsMemoryIsMeasured) {
    auto result = handle_index_stats({{"include_memory", true}}, *indexer_);
    ASSERT_FALSE(result.is_error) << result.text;
    const auto mem = nlohmann::json::parse(result.text)["memory_usage"];
    ASSERT_TRUE(mem.contains("rss_bytes")) << mem.dump();
    EXPECT_GT(mem["rss_bytes"].get<int64_t>(), 0);
    EXPECT_GT(mem["index"]["content_store_bytes"].get<size_t>(), 0u);
    EXPECT_EQ(mem["index"]["total_bytes"].get<size_t>(),
              indexer_->index_size_bytes());
}

TEST_F(ExploreIndexTestFixture, IndexStatsNeverBuiltIsNotReady) {
    Config config;
    config.project.root = tmp_dir_.string();
    MasterIndex empty(config);
    auto j = nlohmann::json::parse(
        handle_index_stats({{"mode", "health"}}, empty).text);
    EXPECT_FALSE(j["server_ready"].get<bool>());
    EXPECT_FALSE(j["component_health"]["symbol_index_ready"].get<bool>());
    EXPECT_FALSE(j["component_health"]["trigram_index_ready"].get<bool>());
}

// The stored file counts are the previous run's until a run commits, so the
// progress block has to come from the live run.
TEST_F(ExploreIndexTestFixture, IndexStatsProgressIsTheLiveRun) {
    write_file("added.go", "package main\nfunc Added() {}\n");
    nlohmann::json during;
    indexer_->set_post_parse_hook([&] {
        during = nlohmann::json::parse(
            handle_index_stats(nlohmann::json::object(), *indexer_).text);
    });
    ASSERT_TRUE(indexer_->index_directory(tmp_dir_.string()));
    indexer_->set_post_parse_hook(nullptr);

    EXPECT_EQ(during["status"], "indexing");
    EXPECT_TRUE(during["server_ready"].get<bool>());
    EXPECT_EQ(during["progress"]["phase"], "merging") << during.dump();
    EXPECT_EQ(during["progress"]["total_files"], 3) << during.dump();
    EXPECT_EQ(during["progress"]["files_processed"], 3) << during.dump();

    auto idle = nlohmann::json::parse(
        handle_index_stats({{"mode", "progress"}}, *indexer_).text);
    EXPECT_FALSE(idle["progress"]["is_indexing"].get<bool>()) << idle.dump();
    EXPECT_EQ(idle["progress"]["phase"], "idle");
}

TEST_F(ExploreIndexTestFixture, IndexStatsWatcherOnlyWhileWatching) {
    auto without = nlohmann::json::parse(
        handle_index_stats(nlohmann::json::object(), *indexer_).text);
    EXPECT_FALSE(without.contains("watcher"));
    auto with = nlohmann::json::parse(
        handle_index_stats(nlohmann::json::object(), *indexer_, WatchStatus{4})
            .text);
    EXPECT_TRUE(with["watcher"]["enabled"].get<bool>());
    EXPECT_EQ(with["watcher"]["pending_events"], 4);
}

// =============================================================================
// debug_info tests
// =============================================================================

TEST_F(ExploreIndexTestFixture, DebugInfoOverview) {
    nlohmann::json params;
    params["mode"] = "overview";
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j["mode"].get<std::string>(), "overview");
    EXPECT_TRUE(j.contains("overview"));
    auto& ov = j["overview"];
    EXPECT_TRUE(ov.contains("total_files"));
    EXPECT_TRUE(ov.contains("total_symbols"));
    EXPECT_TRUE(ov.contains("total_references"));
    EXPECT_TRUE(ov.contains("unique_languages"));
    EXPECT_TRUE(ov.contains("language_breakdown"));
    EXPECT_TRUE(ov.contains("type_breakdown"));
}

TEST_F(ExploreIndexTestFixture, DebugInfoDefault) {
    nlohmann::json params = nlohmann::json::object();
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j["mode"].get<std::string>(), "overview");
}

TEST_F(ExploreIndexTestFixture, DebugInfoSymbols) {
    nlohmann::json params;
    params["mode"] = "symbols";
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("symbols_by_type"));
}

TEST_F(ExploreIndexTestFixture, DebugInfoReferences) {
    nlohmann::json params;
    params["mode"] = "references";
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("top_referenced_symbols"));
}

TEST_F(ExploreIndexTestFixture, DebugInfoFiles) {
    nlohmann::json params;
    params["mode"] = "files";
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j.contains("files_by_language"));
}

// references mode must emit project-root-relative file_path (the absolute
// stored path was leaking — token bloat + machine-dependent output).
TEST_F(ExploreIndexTestFixture, DebugInfoReferencesPathsAreRootRelative) {
    nlohmann::json params;
    params["mode"] = "references";
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    ASSERT_TRUE(j.contains("top_referenced_symbols"));
    ASSERT_FALSE(j["top_referenced_symbols"].empty());
    for (const auto& s : j["top_referenced_symbols"]) {
        auto fp = s["file_path"].get<std::string>();
        EXPECT_NE(fp.front(), '/') << "absolute path leaked: " << fp;
        EXPECT_EQ(fp.find(tmp_dir_.string()), std::string::npos);
    }
}

// files mode accepts a root-relative file_path and returns file_info with a
// root-relative file_path (both directions were broken: rel lookup missed,
// output was absolute).
TEST_F(ExploreIndexTestFixture, DebugInfoFilesByRelativePath) {
    nlohmann::json params;
    params["mode"] = "files";
    params["file_path"] = "main.go";
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    ASSERT_TRUE(j.contains("file_info")) << result.text;
    EXPECT_EQ(j["file_info"]["file_path"].get<std::string>(), "main.go");
}

// files mode also accepts the absolute stored path, normalising the output.
TEST_F(ExploreIndexTestFixture, DebugInfoFilesByAbsolutePath) {
    nlohmann::json params;
    params["mode"] = "files";
    params["file_path"] = (tmp_dir_ / "main.go").string();
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    ASSERT_TRUE(j.contains("file_info"));
    EXPECT_EQ(j["file_info"]["file_path"].get<std::string>(), "main.go");
}

// Fail loud (Karpathy #6): a named-but-unindexed file yields a hint, not a
// silently-omitted file_info.
TEST_F(ExploreIndexTestFixture, DebugInfoFilesUnknownPathEmitsHint) {
    nlohmann::json params;
    params["mode"] = "files";
    params["file_path"] = "does/not/exist.go";
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_FALSE(j.contains("file_info"));
    ASSERT_TRUE(j.contains("hint"));
    EXPECT_NE(j["hint"].get<std::string>().find("does/not/exist.go"),
              std::string::npos);
}

TEST_F(ExploreIndexTestFixture, DebugInfoFilesUnknownIdEmitsHint) {
    nlohmann::json params;
    params["mode"] = "files";
    params["file_id"] = 999999;
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_FALSE(j.contains("file_info"));
    EXPECT_TRUE(j.contains("hint"));
}

TEST_F(ExploreIndexTestFixture, DebugInfoUnknownMode) {
    nlohmann::json params;
    params["mode"] = "invalid_mode";
    auto result = handle_debug_info(params, *indexer_);
    EXPECT_TRUE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j["error"].get<std::string>().find("unknown mode") !=
                std::string::npos);
}

// =============================================================================
// git_analysis tests
// =============================================================================

// The fixture's tmp_dir_ is a bare scratch directory, not a git repo. That is
// an absent environmental precondition, not a tool error: the handler returns
// a successful, self-describing not-applicable payload (available=false +
// reason) — NOT isError (reads as a code failure to agents), and NOT the old
// zeroed "not_available" stub that mimicked real analysis data.
TEST_F(ExploreIndexTestFixture, GitAnalysisReportsUnavailableOnNonGitDir) {
    nlohmann::json params;
    params["scope"] = "wip";
    auto result = handle_git_analysis(params, *indexer_);
    EXPECT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    EXPECT_EQ(j.value("available", true), false);
    EXPECT_NE(j.value("reason", std::string()).find("not a git repository"),
              std::string::npos);
    EXPECT_EQ(j.value("status", std::string()), std::string());  // no stub key
    EXPECT_FALSE(j.contains("summary"));  // no fabricated report data
}

TEST_F(ExploreIndexTestFixture, GitAnalysisRejectsBadScope) {
    nlohmann::json params;
    params["scope"] = "bogus";
    auto result = handle_git_analysis(params, *indexer_);
    EXPECT_TRUE(result.is_error);
}

// Real-repo happy path: git-init a throwaway repo, commit a baseline file, make
// an uncommitted long function (a WIP change), index it, and run the handler.
// Asserts the canonical report shape (summary + metadata) and a metrics finding
// for the over-length function — no mocks, real Provider + Analyzer.
TEST_F(ExploreIndexTestFixture, GitAnalysisRealRepoReturnsReport) {
    auto repo = lci::test::unique_temp_dir("lci_git_analysis_real_test_");
    std::filesystem::remove_all(repo);
    std::filesystem::create_directories(repo);

    auto git = [&](const std::string& args) {
        return test::run_git(repo, args);
    };
    ASSERT_TRUE(git("init"));
    git("config user.email test@test.com");
    git("config user.name test");

    // Baseline committed file (a short, tracked function).
    {
        std::ofstream f(repo / "base.go");
        f << "package main\n\nfunc Huge() int { return 1 }\n";
    }
    ASSERT_TRUE(git("add ."));
    ASSERT_TRUE(git("commit -m baseline"));

    // Uncommitted WIP modification of the tracked file: grow Huge() past 100
    // lines so the metrics analyzer raises a long_function finding. WIP scope
    // compares the working tree against HEAD, so the change must be to a
    // tracked file (an untracked new file is not part of the WIP diff).
    {
        std::ofstream f(repo / "base.go");
        f << "package main\n\nfunc Huge() int {\n\tx := 0\n";
        for (int i = 0; i < 130; ++i) f << "\tx += " << i << "\n";
        f << "\treturn x\n}\n";
    }

    Config cfg;
    cfg.project.root = repo.string();
    MasterIndex idx(cfg);
    idx.index_directory(repo.string());

    nlohmann::json params;
    params["scope"] = "wip";
    auto result = handle_git_analysis(params, idx);
    ASSERT_FALSE(result.is_error) << result.text;

    auto j = nlohmann::json::parse(result.text);
    ASSERT_TRUE(j.contains("summary"));
    ASSERT_TRUE(j.contains("metadata"));
    EXPECT_EQ(j["metadata"].value("scope", std::string()), "wip");
    EXPECT_GE(j["summary"].value("files_changed", 0), 1);
    // The long function must surface as a metrics issue.
    ASSERT_TRUE(j.contains("metrics_issues"));
    EXPECT_FALSE(j["metrics_issues"].empty());

    std::filesystem::remove_all(repo);
}

// Staged scope + duplicate detection — the analyzer's headline feature. This
// leg can't get an e2e golden (the spec corpora sit inside the live repo, so
// staged state is developer-dependent); the deterministic home is this
// throwaway out-of-tree repo. A staged new file re-declares a committed
// function body verbatim; the report must carry an exact duplicate finding
// and count the added symbol.
TEST_F(ExploreIndexTestFixture, GitAnalysisStagedDetectsExactDuplicate) {
    auto repo = lci::test::unique_temp_dir("lci_git_analysis_staged_test_");
    std::filesystem::remove_all(repo);
    std::filesystem::create_directories(repo);

    auto git = [&](const std::string& args) {
        return test::run_git(repo, args);
    };
    ASSERT_TRUE(git("init"));
    git("config user.email test@test.com");
    git("config user.name test");

    const std::string add_fn =
        "func Add(a, b int) int {\n"
        "\tresult := a + b\n"
        "\treturn result\n"
        "}\n";
    {
        std::ofstream f(repo / "math.go");
        f << "package main\n\n" << add_fn;
    }
    ASSERT_TRUE(git("add ."));
    ASSERT_TRUE(git("commit -m baseline"));

    // Staged (not committed) file duplicating the committed body.
    {
        std::ofstream f(repo / "copy.go");
        f << "package main\n\n" << add_fn;
    }
    ASSERT_TRUE(git("add copy.go"));

    Config cfg;
    cfg.project.root = repo.string();
    MasterIndex idx(cfg);
    idx.index_directory(repo.string());

    // Empty OBJECT, matching what dispatch passes when the client omits
    // arguments (a default-constructed json is null and value() throws).
    auto params = nlohmann::json::object();  // scope defaults to staged
    auto result = handle_git_analysis(params, idx);
    ASSERT_FALSE(result.is_error) << result.text;

    auto j = nlohmann::json::parse(result.text);
    ASSERT_TRUE(j.contains("metadata") && j["metadata"].is_object())
        << result.text;
    ASSERT_TRUE(j.contains("summary") && j["summary"].is_object())
        << result.text;
    EXPECT_EQ(j["metadata"].value("scope", std::string()), "staged");
    EXPECT_EQ(j["metadata"].value("target_ref", std::string()), "STAGED");
    EXPECT_GE(j["summary"].value("files_changed", 0), 1);
    EXPECT_GE(j["summary"].value("symbols_added", 0), 1);
    ASSERT_TRUE(j.contains("duplicates")) << result.text;
    ASSERT_FALSE(j["duplicates"].empty());
    // Exactly the one real finding: the staged copy.go duplicating the
    // committed math.go Add. A symbol matching ITSELF (identical
    // new_code/existing_code location) is noise the same-location guard
    // must suppress -- it failed to when index paths were absolute while
    // diff paths were repo-relative.
    bool found_cross_file_exact = false;
    for (const auto& dup : j["duplicates"]) {
        const auto& existing = dup.contains("existing_code")
                                   ? dup["existing_code"]
                                   : nlohmann::json(nullptr);
        ASSERT_TRUE(existing.is_object()) << result.text;
        const auto& fresh = dup["new_code"];
        EXPECT_FALSE(existing.value("file_path", std::string()) ==
                         fresh.value("file_path", std::string()) &&
                     existing.value("start_line", -1) ==
                         fresh.value("start_line", -2))
            << "self-match finding: " << dup.dump();
        if (existing.value("file_path", std::string()) == "math.go" &&
            existing.value("symbol_name", std::string()) == "Add" &&
            dup.value("type", std::string()) == "exact" &&
            dup.value("similarity", 0.0) == 1.0) {
            found_cross_file_exact = true;
        }
    }
    EXPECT_TRUE(found_cross_file_exact) << result.text;

    std::filesystem::remove_all(repo);
}

// macOS CI shape reproduced on any platform: the project root reaches the
// repo through a SYMLINK (/var/folders -> /private/var/folders), so git's
// rev-parse --show-toplevel (symlinks resolved) never prefix-matches the
// index's file paths. The duplicate finder's same-location guard then
// compares an absolute existing path against a repo-relative new path and
// misses, emitting a self-match finding for every changed symbol.
TEST_F(ExploreIndexTestFixture, GitAnalysisSymlinkedRootSuppressesSelfMatch) {
    auto real_repo =
        lci::test::unique_temp_dir("lci_git_analysis_symlink_real_");
    std::filesystem::remove_all(real_repo);
    std::filesystem::create_directories(real_repo);
    auto link = lci::test::unique_temp_dir("lci_git_analysis_symlink_link_");
    std::filesystem::remove_all(link);
    std::error_code ec;
    std::filesystem::create_directory_symlink(real_repo, link, ec);
    if (ec) GTEST_SKIP() << "symlinks unavailable: " << ec.message();

    auto git = [&](const std::string& args) {
        return test::run_git(real_repo, args);
    };
    ASSERT_TRUE(git("init"));
    git("config user.email test@test.com");
    git("config user.name test");

    const std::string add_fn =
        "func Add(a, b int) int {\n"
        "\tresult := a + b\n"
        "\treturn result\n"
        "}\n";
    {
        std::ofstream f(real_repo / "math.go");
        f << "package main\n\n" << add_fn;
    }
    ASSERT_TRUE(git("add ."));
    ASSERT_TRUE(git("commit -m baseline"));
    {
        std::ofstream f(real_repo / "copy.go");
        f << "package main\n\n" << add_fn;
    }
    ASSERT_TRUE(git("add copy.go"));

    // Index THROUGH the symlink: file paths carry the link spelling while
    // git reports the resolved root.
    Config cfg;
    cfg.project.root = link.string();
    MasterIndex idx(cfg);
    idx.index_directory(link.string());

    auto params = nlohmann::json::object();  // scope defaults to staged
    auto result = handle_git_analysis(params, idx);
    ASSERT_FALSE(result.is_error) << result.text;

    auto j = nlohmann::json::parse(result.text);
    ASSERT_TRUE(j.contains("duplicates")) << result.text;
    bool found_cross_file_exact = false;
    for (const auto& dup : j["duplicates"]) {
        const auto& existing = dup["existing_code"];
        const auto& fresh = dup["new_code"];
        EXPECT_FALSE(existing.value("file_path", std::string()) ==
                         fresh.value("file_path", std::string()) &&
                     existing.value("start_line", -1) ==
                         fresh.value("start_line", -2))
            << "self-match finding: " << dup.dump();
        if (existing.value("file_path", std::string()) == "math.go" &&
            dup.value("type", std::string()) == "exact") {
            found_cross_file_exact = true;
        }
    }
    EXPECT_TRUE(found_cross_file_exact) << result.text;

    std::filesystem::remove_all(link);
    std::filesystem::remove_all(real_repo);
}

// Commit and range scopes walk ref resolution paths the staged/wip legs never
// touch (rev-parse of base/target, HEAD~1..HEAD diffs).
TEST_F(ExploreIndexTestFixture, GitAnalysisCommitAndRangeScopes) {
    auto repo = lci::test::unique_temp_dir("lci_git_analysis_commit_test_");
    std::filesystem::remove_all(repo);
    std::filesystem::create_directories(repo);

    auto git = [&](const std::string& args) {
        return test::run_git(repo, args);
    };
    ASSERT_TRUE(git("init"));
    git("config user.email test@test.com");
    git("config user.name test");

    {
        std::ofstream f(repo / "a.go");
        f << "package main\n\nfunc One() int { return 1 }\n";
    }
    ASSERT_TRUE(git("add ."));
    ASSERT_TRUE(git("commit -m first"));
    {
        std::ofstream f(repo / "b.go");
        f << "package main\n\nfunc Two() int { return 2 }\n";
    }
    ASSERT_TRUE(git("add ."));
    ASSERT_TRUE(git("commit -m second"));

    Config cfg;
    cfg.project.root = repo.string();
    MasterIndex idx(cfg);
    idx.index_directory(repo.string());

    {
        nlohmann::json params;
        params["scope"] = "commit";  // last commit vs its parent
        auto result = handle_git_analysis(params, idx);
        ASSERT_FALSE(result.is_error) << result.text;
        auto j = nlohmann::json::parse(result.text);
        EXPECT_EQ(j["metadata"].value("scope", std::string()), "commit");
        EXPECT_GE(j["summary"].value("files_changed", 0), 1);
        EXPECT_GE(j["summary"].value("symbols_added", 0), 1);
    }
    {
        nlohmann::json params;
        params["scope"] = "range";
        params["base_ref"] = "HEAD~1";
        params["target_ref"] = "HEAD";
        auto result = handle_git_analysis(params, idx);
        ASSERT_FALSE(result.is_error) << result.text;
        auto j = nlohmann::json::parse(result.text);
        EXPECT_EQ(j["metadata"].value("scope", std::string()), "range");
        EXPECT_GE(j["summary"].value("files_changed", 0), 1);
    }

    std::filesystem::remove_all(repo);
}

// =============================================================================
// Registration tests
// =============================================================================

TEST_F(ExploreIndexTestFixture, RegisterExploreHandlers) {
    Config config;
    config.project.root = tmp_dir_.string();
    McpServer server(config, *indexer_, nullptr);
    size_t before = server.tool_count();
    register_explore_handlers(server, indexer_.get());
    EXPECT_EQ(server.tool_count(), before + 6);
}

TEST_F(ExploreIndexTestFixture, RegisterIndexHandlers) {
    Config config;
    config.project.root = tmp_dir_.string();
    McpServer server(config, *indexer_, nullptr);
    size_t before = server.tool_count();
    register_index_handlers(server, indexer_.get());
    EXPECT_EQ(server.tool_count(), before + 3);
}

// =============================================================================
// Extension -> language centralization (regression guard)
// =============================================================================

// A .mjs file must classify as "javascript" in the index language breakdown.
// Before ext->language centralization reached this handler, language_from_path
// had no .mjs case and returned "unknown", so index-summary disagreed with the
// analysis-summary (which routes through the central table). This pins the
// index handler to the central lci::language_map classification.
TEST(IndexLanguageCentralization, MjsFileClassifiesAsJavaScript) {
    auto dir = lci::test::unique_temp_dir("lci_mjs_lang_test_");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    {
        std::ofstream out(dir / "foo.mjs");
        out << "export function greet(name) {\n"
               "    return `hello ${name}`;\n"
               "}\n";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());

    nlohmann::json params;
    params["mode"] = "files";
    auto result = handle_debug_info(params, indexer);
    ASSERT_FALSE(result.is_error);
    auto j = nlohmann::json::parse(result.text);
    ASSERT_TRUE(j.contains("files_by_language"));
    const auto& langs = j["files_by_language"];
    EXPECT_TRUE(langs.contains("javascript"))
        << "files_by_language=" << langs.dump();
    EXPECT_FALSE(langs.contains("unknown"))
        << "files_by_language=" << langs.dump();

    std::filesystem::remove_all(dir);
}

// =============================================================================
// callers tool
// =============================================================================

TEST_F(ExploreIndexTestFixture, CallersRequiresName) {
    auto result = handle_callers(nlohmann::json::object(), *indexer_);
    EXPECT_TRUE(result.is_error);
}

TEST_F(ExploreIndexTestFixture, CallersGroupsConfirmedByEnclosingFunction) {
    auto result = handle_callers({{"name", "processPath"}}, *indexer_);
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);

    ASSERT_EQ(j["definitions"].size(), 1u);
    EXPECT_EQ(j["definitions"][0]["name"], "processPath");
    EXPECT_EQ(j["definitions"][0]["file_path"], "main.go");

    ASSERT_EQ(j["total_callers"].get<int>(), 1);
    ASSERT_EQ(j["callers"].size(), 1u);
    const auto& c = j["callers"][0];
    EXPECT_EQ(c["caller"], "HandleRequest");
    EXPECT_EQ(c["file_path"], "main.go");
    EXPECT_EQ(c["call_count"].get<int>(), 1);
    ASSERT_EQ(c["call_lines"].size(), 1u);
    EXPECT_EQ(c["call_lines"][0].get<int>(), 7);
    EXPECT_FALSE(j["truncated"].get<bool>());
}

TEST_F(ExploreIndexTestFixture, CallersUnknownNameFailsLoudWithHint) {
    auto result = handle_callers({{"name", "definitelyMissing"}}, *indexer_);
    ASSERT_FALSE(result.is_error) << result.text;
    auto j = nlohmann::json::parse(result.text);
    EXPECT_TRUE(j["definitions"].empty());
    EXPECT_EQ(j["total_callers"].get<int>(), 0);
    EXPECT_TRUE(j.contains("hint"));
}

}  // namespace
}  // namespace mcp
}  // namespace lci
