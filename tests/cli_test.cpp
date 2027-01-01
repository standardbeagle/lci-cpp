#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#ifndef _WIN32
#include <sys/wait.h>  // WEXITSTATUS for the merged-output CLI runner
#endif

#include <lci/cli/commands.h>
#include <lci/config.h>
#include <lci/core/portable.h>
#include <lci/core/subprocess.h>
#include <lci/core/symbol_filter.h>
#include <lci/language_map.h>
#include <lci/search/search_options.h>
#include <lci/server/client.h>
#include <lci/server/server.h>

#include "../src/cli/ast_filters.h"
#include "../src/cli/grep_filters.h"
#include "../src/cli/name_aggregation.h"
#include "../src/cli/query_parser.h"
#include "../src/cli/rank_options.h"
#include "../src/cli/search_shared.h"
#include "../src/cli/symbol_filters.h"
#include "../src/cli/tree_formatter.h"
#include "lci_binary.h"
#include "unique_temp.h"

namespace lci {
namespace cli {

// Validates the JSON shape run_callers renders in text mode. Returns false
// with a message naming the offending key when a required key is missing or
// mistyped; never throws on absent keys. Defined in src/cli/commands.cpp.
bool callers_report_valid(const nlohmann::json& report, std::string& error);

namespace {

// -- load_config_with_overrides tests -----------------------------------------

TEST(CliConfigTest, DefaultFlagsProduceValidConfig) {
    GlobalFlags flags;
    Config cfg;
    std::string err = load_config_with_overrides(flags, cfg);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_FALSE(cfg.project.root.empty());
}

TEST(CliConfigTest, RootOverrideApplied) {
    GlobalFlags flags;
    auto tmp = std::filesystem::temp_directory_path();
    flags.root = tmp.string();
    Config cfg;
    std::string err = load_config_with_overrides(flags, cfg);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(cfg.project.root, std::filesystem::absolute(tmp).string());
}

TEST(CliConfigTest, IncludeOverrideReplacesConfig) {
    GlobalFlags flags;
    flags.include = {"*.go", "*.rs"};
    Config cfg;
    std::string err = load_config_with_overrides(flags, cfg);
    EXPECT_TRUE(err.empty()) << err;
    ASSERT_EQ(cfg.include.size(), 2u);
    EXPECT_EQ(cfg.include[0], "*.go");
    EXPECT_EQ(cfg.include[1], "*.rs");
}

TEST(CliConfigTest, ExcludeOverrideAppendsToConfig) {
    GlobalFlags flags;
    flags.exclude = {"vendor/**"};
    Config cfg;
    std::string err = load_config_with_overrides(flags, cfg);
    EXPECT_TRUE(err.empty()) << err;
    bool found = false;
    for (auto& e : cfg.exclude) {
        if (e == "vendor/**") found = true;
    }
    EXPECT_TRUE(found);
}

// -- def zero-result diagnosis helpers ----------------------------------------

TEST(CliDefDiagnosisTest, RecognizesPythonFromImport) {
    EXPECT_TRUE(line_imports_symbol("from joblib import effective_n_jobs",
                                    "effective_n_jobs"));
    EXPECT_EQ(import_module_of("from joblib import effective_n_jobs"), "joblib");
}

TEST(CliDefDiagnosisTest, RecognizesPythonFromImportIndented) {
    EXPECT_TRUE(line_imports_symbol("    from joblib import Memory", "Memory"));
    EXPECT_EQ(import_module_of("    from joblib import Memory"), "joblib");
}

TEST(CliDefDiagnosisTest, RecognizesPlainImport) {
    EXPECT_TRUE(line_imports_symbol("import numpy", "numpy"));
    // Plain import has no `from` module; caller prints the line verbatim.
    EXPECT_EQ(import_module_of("import numpy"), "");
}

TEST(CliDefDiagnosisTest, RejectsUsageLine) {
    // A call site mentions the symbol but is not an import — must not be
    // misclassified as an import site.
    EXPECT_FALSE(line_imports_symbol("    n = effective_n_jobs(self.n_jobs)",
                                     "effective_n_jobs"));
}

TEST(CliDefDiagnosisTest, RejectsImportLineWithoutSymbol) {
    // The line is an import, but of a different symbol — not this one's site.
    EXPECT_FALSE(
        line_imports_symbol("from joblib import Parallel", "effective_n_jobs"));
}

TEST(CliDefDiagnosisTest, DoesNotMatchImportInsideIdentifier) {
    // "important" contains "import" as a substring but is not an import stmt.
    EXPECT_FALSE(
        line_imports_symbol("important = compute_important(x)", "important"));
}

// -- refs ranking (code-context vs lexical partition) -------------------------

namespace {

ReferenceLocation make_ref(std::string file, int line, int column,
                           std::string context) {
    ReferenceLocation r;
    r.file_path = std::move(file);
    r.line = line;
    r.column = column;
    r.context = std::move(context);
    return r;
}

}  // namespace

// The core discrimination: a `@deprecated` decorator usage is a code
// reference, while the same word inside a docstring is lexical-only noise.
// Column is a 0-based byte offset (the one column contract,
// include/lci/cli/column.h) and points at the match ("deprecated").
TEST(CliRefsPartitionTest, DecoratorIsCodeDocstringIsLexical) {
    std::vector<ReferenceLocation> refs = {
        // Docstring hit — appears FIRST in the raw text-search results, which
        // is exactly the noise-outranks-code failure we are fixing.
        make_ref("a.py", 3, 7, "    \"\"\"This is deprecated behavior.\"\"\""),
        // Decorator usage — real code reference.
        make_ref("b.py", 10, 1, "@deprecated"),
    };

    PartitionedReferences parts = partition_references(refs);

    ASSERT_EQ(parts.code.size(), 1u);
    ASSERT_EQ(parts.lexical.size(), 1u);
    EXPECT_EQ(parts.code[0].file_path, "b.py");
    EXPECT_EQ(parts.lexical[0].file_path, "a.py");
}

// The partition must produce a top-to-bottom ordering where every code
// reference precedes every lexical-only one, regardless of the input order.
TEST(CliRefsPartitionTest, CodeAlwaysPrecedesLexicalInMergedOrder) {
    std::vector<ReferenceLocation> refs = {
        make_ref("doc.py", 1, 4, "# deprecated: use foo instead"),  // comment
        make_ref("use.py", 2, 0, "deprecated(func)"),               // call
        make_ref("s.py", 3, 11, "msg = \"deprecated api\""),        // string
        make_ref("imp.py", 4, 19, "from x import deprecated"),      // import
    };

    PartitionedReferences parts = partition_references(refs);

    // Merge as run_refs prints: code first, then lexical.
    std::vector<std::string> order;
    for (const auto& r : parts.code) order.push_back(r.file_path);
    for (const auto& r : parts.lexical) order.push_back(r.file_path);

    // Code refs (call + import) precede lexical refs (comment + string), and
    // each group keeps its original relative order.
    EXPECT_EQ(order, (std::vector<std::string>{"use.py", "imp.py", "doc.py",
                                               "s.py"}));
}

// A ref with no line text cannot be classified; keep it as code-context so a
// possibly-real reference is never silently hidden.
TEST(CliRefsPartitionTest, EmptyContextIsKeptAsCode) {
    std::vector<ReferenceLocation> refs = {make_ref("x.py", 1, -1, "")};
    PartitionedReferences parts = partition_references(refs);
    EXPECT_EQ(parts.code.size(), 1u);
    EXPECT_TRUE(parts.lexical.empty());
}

// The load-bearing case for real corpora: sklearn docstrings are multi-line
// triple-quoted strings, so a `deprecated` mention on an INTERIOR line carries
// no quote of its own and escapes the single-line classifiers. The mask must
// flag those interior lines while leaving surrounding code (the decorator,
// the def) unmarked — otherwise docstring prose outranks a `@deprecated` usage.
TEST(CliRefsPartitionTest, MultiLineDocstringInteriorLinesAreMasked) {
    std::vector<std::string> lines = {
        "@deprecated(\"1.9\")",           // 1: decorator — code
        "def f(x):",                       // 2: code
        "    \"\"\"Short summary.",        // 3: opens docstring
        "",                                // 4: interior
        "    .. deprecated:: 1.9",         // 5: interior prose (the noise)
        "       use g instead.",           // 6: interior
        "    \"\"\"",                       // 7: closes docstring
        "    return deprecated_call(x)",   // 8: code
    };

    std::vector<bool> mask = python_docstring_line_mask(lines);
    ASSERT_EQ(mask.size(), lines.size());

    EXPECT_FALSE(mask[0]);  // @deprecated decorator is code, never masked
    EXPECT_FALSE(mask[1]);  // def line
    EXPECT_FALSE(mask[2]);  // opener line handled by single-line classifier
    EXPECT_TRUE(mask[3]);   // interior blank
    EXPECT_TRUE(mask[4]);   // ".. deprecated:: 1.9" — the docstring noise
    EXPECT_TRUE(mask[5]);   // interior prose
    EXPECT_FALSE(mask[7]);  // code after the docstring closes
}

// Single-line triple-quoted strings must not leave the scanner stuck "inside"
// a docstring for the rest of the file.
TEST(CliRefsPartitionTest, SameLineTripleQuoteDoesNotLeak) {
    std::vector<std::string> lines = {
        "x = \"\"\"one line deprecated\"\"\"",  // opens and closes
        "y = deprecated(x)",                     // must be code
    };
    std::vector<bool> mask = python_docstring_line_mask(lines);
    EXPECT_FALSE(mask[0]);
    EXPECT_FALSE(mask[1]);
}

// -- format helpers -----------------------------------------------------------

TEST(CliFormatTest, FormatBytesSmall) {
    EXPECT_EQ(format_bytes(500), "500 bytes");
}

TEST(CliFormatTest, FormatBytesKB) {
    std::string result = format_bytes(2048);
    EXPECT_NE(result.find("KB"), std::string::npos);
}

TEST(CliFormatTest, FormatBytesMB) {
    std::string result = format_bytes(5 * 1024 * 1024);
    EXPECT_NE(result.find("MB"), std::string::npos);
}

TEST(CliFormatTest, FormatBytesGB) {
    std::string result = format_bytes(int64_t{2} * 1024 * 1024 * 1024);
    EXPECT_NE(result.find("GB"), std::string::npos);
}

TEST(CliFormatTest, FormatMillisecondsSmall) {
    EXPECT_EQ(format_milliseconds(42), "42 ms");
}

TEST(CliFormatTest, FormatMillisecondsSeconds) {
    std::string result = format_milliseconds(5500);
    EXPECT_NE(result.find("seconds"), std::string::npos);
}

TEST(CliFormatTest, FormatMillisecondsMinutes) {
    std::string result = format_milliseconds(120000);
    EXPECT_NE(result.find("minutes"), std::string::npos);
}

TEST(CliFormatTest, FormatSecondsSmall) {
    std::string result = format_seconds(45.0);
    EXPECT_NE(result.find("seconds"), std::string::npos);
}

TEST(CliFormatTest, FormatSecondsMinutes) {
    std::string result = format_seconds(300.0);
    EXPECT_NE(result.find("minutes"), std::string::npos);
}

TEST(CliFormatTest, FormatSecondsHours) {
    std::string result = format_seconds(7200.0);
    EXPECT_NE(result.find("hours"), std::string::npos);
}

TEST(CliFormatTest, FormatSecondsDays) {
    std::string result = format_seconds(200000.0);
    EXPECT_NE(result.find("days"), std::string::npos);
}

// -- MCP auto-detection -------------------------------------------------------

TEST(CliMcpDetectTest, DefaultReturnsFalseInTerminal) {
    // In a test runner, stdin is typically a terminal or redirected.
    // We just verify the function doesn't crash.
    // When connected to a terminal, it should return false.
    // When piped (as in CI), it may return true - both are valid.
    (void)is_mcp_mode();
}

TEST(CliMcpDetectTest, EnvVariableOverride) {
    // Save and restore env
    const char* old = std::getenv("LCI_MCP_MODE");
    lci::portable::set_env("LCI_MCP_MODE", "1");
    EXPECT_TRUE(is_mcp_mode());
    if (old) {
        lci::portable::set_env("LCI_MCP_MODE", old);
    } else {
        lci::portable::unset_env("LCI_MCP_MODE");
    }
}

// -- -c/--config threading ----------------------------------------------------

TEST(CliConfigFlagTest, NamedConfigFileIsActuallyLoaded) {
    // The flag was parsed and then discarded: every command read
    // <root>/.lci.kdl no matter what the user named.
    auto dir = lci::test::unique_temp_dir("lci_cli_config_flag_");
    std::filesystem::create_directories(dir);

    {
        std::ofstream f(dir / ".lci.kdl");
        f << "search {\n  default_context_lines 11\n}\n";
    }
    {
        std::ofstream f(dir / "alt.kdl");
        f << "search {\n  default_context_lines 77\n}\n";
    }

    GlobalFlags flags;
    flags.root = dir.string();
    flags.config_path = (dir / "alt.kdl").string();

    Config cfg;
    std::string err = load_config_with_overrides(flags, cfg);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(cfg.search.default_context_lines, 77);

    // Discrimination partner: the default path still reads .lci.kdl.
    GlobalFlags defaults;
    defaults.root = dir.string();
    Config default_cfg;
    err = load_config_with_overrides(defaults, default_cfg);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(default_cfg.search.default_context_lines, 11);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST(CliConfigFlagTest, MissingNamedConfigFileFailsFast) {
    auto dir = lci::test::unique_temp_dir("lci_cli_config_missing_");
    std::filesystem::create_directories(dir);

    GlobalFlags flags;
    flags.root = dir.string();
    flags.config_path = (dir / "nope.kdl").string();

    Config cfg;
    std::string err = load_config_with_overrides(flags, cfg);
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("nope.kdl"), std::string::npos) << err;

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// -- config init command tests (no server needed) -----------------------------

TEST(CliConfigInitTest, KdlFormatCreatesFile) {
    std::string test_file =
        (std::filesystem::temp_directory_path() / "lci_test_config_init.kdl")
            .string();
    std::remove(test_file.c_str());

    GlobalFlags flags;
    int rc = run_config_init(flags, "kdl", test_file, false, false);
    EXPECT_EQ(rc, 0);

    std::ifstream ifs(test_file);
    ASSERT_TRUE(ifs.good());
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    EXPECT_NE(content.find("project"), std::string::npos);
    EXPECT_NE(content.find("index"), std::string::npos);
    std::remove(test_file.c_str());
}

// `config init` writes no key the loader would answer with a warning.
TEST(CliConfigInitTest, GeneratedConfigsLoadWithoutWarnings) {
    namespace fs = std::filesystem;
    for (bool minimal : {false, true}) {
        const auto dir = lci::test::unique_temp_dir("lci_config_init_");
        fs::create_directories(dir);
        GlobalFlags flags;
        ASSERT_EQ(run_config_init(flags, "kdl", (dir / ".lci.kdl").string(),
                                  false, minimal),
                  0);
        const auto result = load_config(dir.string());
        ASSERT_TRUE(result.ok()) << result.error;
        EXPECT_TRUE(result.warnings.empty())
            << "minimal=" << minimal << ": " << result.warnings.front();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
}

TEST(CliConfigInitTest, MinimalKdlCreatesFile) {
    std::string test_file =
        (std::filesystem::temp_directory_path() / "lci_test_config_init_min.kdl")
            .string();
    std::remove(test_file.c_str());

    GlobalFlags flags;
    int rc = run_config_init(flags, "kdl", test_file, false, true);
    EXPECT_EQ(rc, 0);

    std::ifstream ifs(test_file);
    ASSERT_TRUE(ifs.good());
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    EXPECT_NE(content.find("index"), std::string::npos);
    // Minimal should not have a project { } block
    EXPECT_EQ(content.find("project {"), std::string::npos);
    std::remove(test_file.c_str());
}

// An include or exclude section REPLACES the built-in list, so a template
// that ships either one active silently narrows what a fresh project
// indexes (the full template used to index only *.rs/*.zig/*.lua).
TEST(CliConfigInitTest, GeneratedConfigsKeepDefaultIncludeAndExclude) {
    const lci::Config defaults = lci::make_default_config();
    for (bool minimal : {false, true}) {
        std::string test_file =
            (std::filesystem::temp_directory_path() /
             (minimal ? "lci_test_init_defaults_min.kdl"
                      : "lci_test_init_defaults_full.kdl"))
                .string();
        std::remove(test_file.c_str());

        GlobalFlags flags;
        ASSERT_EQ(run_config_init(flags, "kdl", test_file, false, minimal), 0);

        std::ifstream ifs(test_file);
        ASSERT_TRUE(ifs.good());
        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
        std::remove(test_file.c_str());

        std::string error;
        lci::Config parsed = lci::parse_kdl_content(content, error);
        ASSERT_TRUE(error.empty()) << "minimal=" << minimal << ": " << error;
        EXPECT_EQ(parsed.include, defaults.include) << "minimal=" << minimal;
        EXPECT_EQ(parsed.exclude, defaults.exclude) << "minimal=" << minimal;
    }
}

TEST(CliConfigInitTest, YamlFormatIsRejected) {
    // `-f yaml` used to default its output name to ".lci.kdl" and write YAML
    // into it, so the next `lci` run failed to parse the config it had just
    // generated. The KDL loader is the only loader that exists.
    std::string test_file =
        (std::filesystem::temp_directory_path() / "lci_test_config_init.yaml")
            .string();
    std::remove(test_file.c_str());

    GlobalFlags flags;
    EXPECT_EQ(run_config_init(flags, "yaml", test_file, false, false), 1);
    EXPECT_FALSE(std::filesystem::exists(test_file));

    // Refused before any default filename is chosen, so no ".lci.kdl" is
    // clobbered either.
    EXPECT_EQ(run_config_init(flags, "yaml", "", false, false), 1);
}

TEST(CliConfigInitTest, JsonFormatIsRejected) {
    // `config init -f json` used to write a ".lci.kdl.json" file the loader
    // never reads back. Removed: KDL is the only config format.
    std::string test_file =
        (std::filesystem::temp_directory_path() / "lci_test_config_init.json")
            .string();
    std::remove(test_file.c_str());

    GlobalFlags flags;
    EXPECT_EQ(run_config_init(flags, "json", test_file, false, false), 1);
    EXPECT_FALSE(std::filesystem::exists(test_file));
}

TEST(CliConfigInitTest, RefusesOverwriteWithoutForce) {
    std::string test_file =
        (std::filesystem::temp_directory_path() / "lci_test_config_exists.kdl")
            .string();
    // Create file first
    {
        std::ofstream ofs(test_file);
        ofs << "existing";
    }

    GlobalFlags flags;
    int rc = run_config_init(flags, "kdl", test_file, false, false);
    EXPECT_EQ(rc, 1);

    // With force it should succeed
    rc = run_config_init(flags, "kdl", test_file, true, false);
    EXPECT_EQ(rc, 0);
    std::remove(test_file.c_str());
}

TEST(CliConfigInitTest, UnsupportedFormatFails) {
    GlobalFlags flags;
    std::string xml_path =
        (std::filesystem::temp_directory_path() / "lci_test.xml").string();
    int rc = run_config_init(flags, "xml", xml_path, false, false);
    EXPECT_EQ(rc, 1);
}

// -- config validate command tests --------------------------------------------

TEST(CliConfigValidateTest, ValidConfigReturnsZero) {
    GlobalFlags flags;
    int rc = run_config_validate(flags);
    EXPECT_EQ(rc, 0);
}

// -- config show command tests ------------------------------------------------

TEST(CliConfigShowTest, TableFormatReturnsZero) {
    GlobalFlags flags;
    int rc = run_config_show(flags, "table");
    EXPECT_EQ(rc, 0);
}

TEST(CliConfigShowTest, JsonFormatReturnsZero) {
    GlobalFlags flags;
    int rc = run_config_show(flags, "json");
    EXPECT_EQ(rc, 0);
}

TEST(CliConfigShowTest, UnsupportedFormatFails) {
    // Help text used to advertise "kdl, yaml, json, table" while the
    // implementation only ever emitted json or table (silently falling
    // through to table for anything else). Fail fast instead.
    GlobalFlags flags;
    EXPECT_EQ(run_config_show(flags, "yaml"), 1);
    EXPECT_EQ(run_config_show(flags, "kdl"), 1);
}

// -- nested subcommand + global flag fallthrough ------------------------------
// `lci config show -r <dir>` must parse: -r is a global option of the root
// app, accepted after a nested subcommand. main.cpp sets fallthrough() only
// on top-level subcommands, so CLI11 rejects the trailing -r with
// "argument was not expected" when the subcommand is nested (config show).

TEST(CliSubcommandTest, NestedSubcommandAcceptsGlobalRootFlag) {
    // Requires the built `lci` binary next to this test tree
    // (build/<preset>/src/lci); the test binary lives in build/<preset>/tests.
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;

    const auto root = lci::test::unique_temp_dir("lci_cli_subcmd_");
    fs::create_directories(root);
    std::string out;
    EXPECT_TRUE(subprocess::run_capture(
        {lci_bin.string(), "config", "show", "-r", root.string()}, "", out));
    std::error_code ec;
    fs::remove_all(root, ec);
}

// -- arrow patterns through the real binary ----------------------------------
// `lci search '->next'`: CLI11 never assigns a dash-prefixed token to a
// positional, so without the argv escape in main.cpp the parse aborts with
// "pattern is required" BEFORE query_parser.h runs. A parser unit test
// cannot observe that rejection — these drive the built binary.

TEST(CliSubcommandTest, ArrowPatternParsesAsContent) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;

    const auto root = lci::test::unique_temp_dir("lci_cli_arrow_");
    fs::create_directories(root);
    {
        std::ofstream f(root / "a.cpp");
        f << "struct N { N* next; };\n"
             "int go(N* n) { return n ->next != nullptr; }\n"
             "int other(N* n) { return n->prev != nullptr; }\n";
    }

    // Bare arrow token: normal search exit + the match, not a parse error.
    std::string out;
    EXPECT_TRUE(subprocess::run_capture(
        {lci_bin.string(), "search", "->next", "-r", root.string()}, "",
        out));
    EXPECT_NE(out.find("a.cpp"), std::string::npos) << out;

    // Arrow token after a term stays content, not an exclusion (guards the
    // query_parser gate from 4a0080a end to end).
    out.clear();
    EXPECT_TRUE(subprocess::run_capture(
        {lci_bin.string(), "search", "n ->next", "-r", root.string()}, "",
        out));
    EXPECT_NE(out.find("a.cpp"), std::string::npos) << out;

    std::string ignored;
    subprocess::run_capture(
        {lci_bin.string(), "shutdown", "-r", root.string()}, "", ignored);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CliSubcommandTest, QuotedExclusionStillParses) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;

    const auto root = lci::test::unique_temp_dir("lci_cli_excl_");
    fs::create_directories(root);
    {
        std::ofstream f(root / "b.txt");
        f << "foo bar\nfoo baz\n";
    }

    // `lci search 'foo -bar'` must run as a normal search — the `-bar`
    // exclusion directive is query_parser's job (PlainExclusionStillWorks),
    // and the argv escape must not disturb it.
    std::string out;
    EXPECT_TRUE(subprocess::run_capture(
        {lci_bin.string(), "search", "foo -bar", "-r", root.string()}, "",
        out));
    EXPECT_NE(out.find("b.txt"), std::string::npos) << out;

    std::string ignored;
    subprocess::run_capture(
        {lci_bin.string(), "shutdown", "-r", root.string()}, "", ignored);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CliSubcommandTest, UnknownOptionStillErrors) {
    // The arrow fix must not disable option validation: a genuine unknown
    // option is still a parse error, not silently swallowed as content.
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;

    const auto root = lci::test::unique_temp_dir("lci_cli_badopt_");
    fs::create_directories(root);
    std::string out;
    EXPECT_FALSE(subprocess::run_capture(
        {lci_bin.string(), "search", "foo", "--nosuchflag", "-r",
         root.string()},
        "", out));
    std::error_code ec;
    fs::remove_all(root, ec);
}

// -- git-analyze validation tests ---------------------------------------------

TEST(CliGitAnalyzeTest, InvalidScopeFails) {
    GlobalFlags flags;
    int rc = run_git_analyze(flags, "invalid", "", "", {}, 0.8, 20, false);
    EXPECT_EQ(rc, 1);
}

TEST(CliGitAnalyzeTest, RangeScopeRequiresBase) {
    GlobalFlags flags;
    int rc = run_git_analyze(flags, "range", "", "", {}, 0.8, 20, false);
    EXPECT_EQ(rc, 1);
}

// -- grep filter helpers ------------------------------------------------------
//
// Direct unit tests for the pure helpers that back `lci grep --context N`,
// `--exclude-tests`, and `--exclude-comments`. These avoid the server hop so
// the heuristics can be exercised exhaustively without indexing a corpus.

namespace gf = ::lci::cli::grep_filters;

// -- Path-scope resolution (blocker 2: root-relative normalization) ----------
//
// resolve_scope_paths must convert an absolute or cwd-relative positional into
// the root-relative form the index matches against. Purely lexical, so these
// exercise it with synthetic root/cwd values and no disk access.

TEST(GrepScopePaths, AbsolutePathUnderRootBecomesRootRelative) {
    auto out = gf::resolve_scope_paths({"/home/u/proj/src/a.cpp"},
                                       "/home/u/proj", "/tmp");
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out.front(), "src/a.cpp");
}

TEST(GrepScopePaths, CwdRelativeFromSubdirBecomesRootRelative) {
    // Run from a subdirectory whose cwd != indexed root: a bare relative token
    // must resolve against the root, not silently match nothing.
    auto out = gf::resolve_scope_paths({"utils"}, "/home/u/proj",
                                       "/home/u/proj/pkg");
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out.front(), "pkg/utils");
}

TEST(GrepScopePaths, RelativeTokenAtRootAndDotSlashNormalize) {
    // cwd == root: relative token unchanged; leading ./ stripped.
    EXPECT_EQ(gf::resolve_scope_paths({"src/a.cpp"}, "/home/u/proj",
                                      "/home/u/proj")
                  .front(),
              "src/a.cpp");
    EXPECT_EQ(gf::resolve_scope_paths({"./src"}, "/home/u/proj", "/home/u/proj")
                  .front(),
              "src");
}

TEST(GrepScopePaths, PathEscapingRootLeftUnchanged) {
    // A path outside the indexed root cannot be expressed root-relative; leave
    // it verbatim so the server-side index-membership check rejects it loudly.
    auto out = gf::resolve_scope_paths({"/etc/passwd"}, "/home/u/proj",
                                       "/home/u/proj");
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out.front(), "/etc/passwd");
}

// -- regex_literal_seeds ------------------------------------------------------
//
// The seed set for `grep -E` / `search -E`. The former single longest-run
// seed was alternation-blind: err-lookup's production Rust detector
// `\b(?:panic|unreachable|todo|unimplemented)!\s*\(` seeded only
// "unimplemented" and returned 1 of 1203 real sites.

TEST(RegexLiteralSeeds, AlternationYieldsEveryBranch) {
    auto seeds = grep_filters::regex_literal_seeds(
        R"(\b(?:panic|unreachable|todo|unimplemented)!\s*\()", false);
    EXPECT_EQ(seeds, (std::vector<std::string>{
                         "panic", "unreachable", "todo", "unimplemented"}));
}

TEST(RegexLiteralSeeds, HttpStatusAlternation) {
    auto seeds = grep_filters::regex_literal_seeds(
        R"(\b(?:status|sendStatus|writeHead)\s*\(\s*[45]\d\d\b)", false);
    EXPECT_EQ(seeds, (std::vector<std::string>{"status", "sendStatus",
                                               "writeHead"}));
}

TEST(RegexLiteralSeeds, EscapedDotJoinsRuns) {
    auto seeds =
        grep_filters::regex_literal_seeds(R"(\berrors\.New\s*\()", false);
    EXPECT_EQ(seeds, (std::vector<std::string>{"errors.New"}));
}

TEST(RegexLiteralSeeds, QuantifierDropsPrecedingChar) {
    // `abc*` can match "ab" — the run must not include the quantified char.
    auto star = grep_filters::regex_literal_seeds("abcd*efg", false);
    EXPECT_EQ(star, (std::vector<std::string>{"abc", "efg"}));
    // `+` requires its char, so the full run stands.
    auto plus = grep_filters::regex_literal_seeds("abcd+", false);
    EXPECT_EQ(plus, (std::vector<std::string>{"abcd"}));
    auto brace = grep_filters::regex_literal_seeds("abcd{2,3}x", false);
    EXPECT_EQ(brace, (std::vector<std::string>{"abc"}));
}

TEST(RegexLiteralSeeds, ShortRunsAndPureMetaYieldNothing) {
    EXPECT_TRUE(grep_filters::regex_literal_seeds(R"(\d+)", false).empty());
    EXPECT_TRUE(grep_filters::regex_literal_seeds("a|b", false).empty());
}

TEST(RegexLiteralSeeds, DuplicateRunsDedup) {
    auto seeds = grep_filters::regex_literal_seeds("foo.*foo.*bar", false);
    EXPECT_EQ(seeds, (std::vector<std::string>{"foo", "bar"}));
}

// -- regex_every_match_has_seed ------------------------------------------------
//
// The per-branch decision behind the S12.6 fix: the trigram-seeded fast path
// is sound only when EVERY match of the pattern carries a bankable seed. A
// false here routes `lci search -E` to the full scan (and fails `lci grep -E`
// loudly); a true keeps the indexed path. These pin BOTH directions so the
// fallback stays per-branch and never degrades into a blanket full scan.

TEST(AlternationSeedTest, UnseededBranchForcesFallback) {
    // The root-cause pattern: "ab" has no >=3-char literal.
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed("foobar|ab", false));
    // Nested group, same defect shape.
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed("(foobar|ab)", false));
    // Optional group: `x(?:abc)?` can match "x", which carries no seed.
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed("x(?:abc)?", false));
    // Quantified-away runs: `ab*` can match "a"; `abc{0,2}` only guarantees
    // "ab" (the `{0,2}` makes the 'c' optional) — neither reaches 3 chars.
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed("ab*", false));
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed("abc{0,2}", false));
    // Pure meta.
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed(R"(\d+)", false));
    // Escapes whose argument bytes are not literal text: the extractor
    // banks "41bc" / "Labc" as seeds no match carries, so claiming
    // "seeded" here would silently drop every match (review finding).
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed(R"(\x41bc)", false));
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed(R"(\x{41}bcd)", false));
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed(R"(\pLabc)", false));
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed(R"(\Qa.b\Ecd)", false));
}

TEST(AlternationSeedTest, SeededPatternKeepsTrigramIndex) {
    // Every branch seedable -> indexed fast path stays.
    EXPECT_TRUE(grep_filters::regex_every_match_has_seed("foobar|barbaz", false));
    EXPECT_TRUE(grep_filters::regex_every_match_has_seed("foobar", false));
    // A required outer literal covers an unseedable inner alternation:
    // every match of `foo(bar|ab)` contains "foo".
    EXPECT_TRUE(grep_filters::regex_every_match_has_seed("foo(bar|ab)", false));
    // `+` requires its char; `*` only drops the one quantified char.
    EXPECT_TRUE(grep_filters::regex_every_match_has_seed("abcd+", false));
    EXPECT_TRUE(grep_filters::regex_every_match_has_seed("abcde*", false));
    // The production detector that motivated the multi-seed extractor.
    EXPECT_TRUE(grep_filters::regex_every_match_has_seed(
        R"(\b(?:panic|unreachable|todo|unimplemented)!\s*\()", false));
}

// Escape and case-fold classes the seed walkers used to read as literal
// text (review S3). Each one certified a present match absent: the seed
// path searched a literal no matching line carries.
TEST(AlternationSeedTest, InlineCaseFlagForcesFallback) {
    // The seed is searched case-SENSITIVELY, but (?i) lets the regex match
    // "FOOBAR", which carries no "foobar" seed.
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed("(?i)foobar", false));
    EXPECT_FALSE(
        grep_filters::regex_every_match_has_seed("(?i:foobar)", false));
    EXPECT_FALSE(
        grep_filters::regex_every_match_has_seed("abc(?i)defgh", false));
    // Flag groups that do not fold case keep the index, and their flags are
    // syntax: the seed is "foobar", never "s:foobar".
    EXPECT_TRUE(grep_filters::regex_every_match_has_seed("(?s:foobar)", false));
    EXPECT_EQ(grep_filters::regex_literal_seeds("(?s:foobar)", false),
              (std::vector<std::string>{"foobar"}));
}

TEST(AlternationSeedTest, OctalEscapeForcesFallback) {
    // RE2 reads \101 as 'A': the extractor banked "101bcd", which no match
    // ("Abcd") carries.
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed(R"(\101bcd)", false));
    EXPECT_FALSE(grep_filters::regex_every_match_has_seed(R"(\0abcd)", false));
}

TEST(AlternationSeedTest, CaseFoldedSeedsAvoidBytesTheIndexCannotFold) {
    // Under -i RE2 folds Unicode-aware (probed: "kelvin" matches U+212A+
    // "elvin", "class" matches "claſſ", "café" matches
    // "CAFÉ") while the index folds ASCII only. A -i seed must hold no
    // k, s or non-ASCII byte, and both walkers must agree on that.
    using grep_filters::regex_every_match_has_seed;
    using grep_filters::regex_literal_seeds;
    EXPECT_EQ(regex_literal_seeds("kelvin", true),
              (std::vector<std::string>{"elvin"}));
    EXPECT_TRUE(regex_every_match_has_seed("kelvin", true));
    EXPECT_EQ(regex_literal_seeds("caf\xC3\xA9_au_lait", true),
              (std::vector<std::string>{"caf", "_au_lait"}));
    EXPECT_TRUE(regex_every_match_has_seed("caf\xC3\xA9_au_lait", true));
    // The run breaks at each s: "cla" stays a sound seed.
    EXPECT_EQ(regex_literal_seeds("class", true),
              (std::vector<std::string>{"cla"}));
    EXPECT_TRUE(regex_every_match_has_seed("class", true));
    // No foldable-safe run of 3 is left: full scan.
    EXPECT_FALSE(regex_every_match_has_seed("kiss", true));
    EXPECT_TRUE(regex_literal_seeds("kiss", true).empty());
    EXPECT_FALSE(regex_every_match_has_seed("\xC3\xA9t\xC3\xA9", true));
    // Case-sensitive search keeps every byte in the seed.
    EXPECT_EQ(regex_literal_seeds("kelvin", false),
              (std::vector<std::string>{"kelvin"}));
    EXPECT_TRUE(regex_every_match_has_seed("class", false));
}

// The one comment-classification predicate, shared by CLI and MCP.
TEST(GrepFiltersComment, LineSlashSlashIsComment) {
    EXPECT_TRUE(lci::line_is_comment_only("// hello", LangId::Cpp));
    EXPECT_TRUE(lci::line_is_comment_only("    // indented", LangId::Cpp));
    EXPECT_TRUE(lci::line_is_comment_only("\t// tabbed", LangId::Cpp));
}

TEST(GrepFiltersComment, LineHashIsLanguageGated) {
    // '#' is a comment only where the language says so: Python/Ruby yes,
    // C/C++ no (2,345 '#' lines under src/+include/ are ALL preprocessor
    // code), PHP yes except the '#[' attribute syntax.
    EXPECT_TRUE(lci::line_is_comment_only("# python", LangId::Python));
    EXPECT_TRUE(lci::line_is_comment_only("# note", LangId::Ruby));
    EXPECT_TRUE(lci::line_is_comment_only("# note", LangId::PHP));
    EXPECT_FALSE(lci::line_is_comment_only("#[Route('/x')]", LangId::PHP));
    EXPECT_FALSE(lci::line_is_comment_only("  #include", LangId::Cpp));
}

TEST(GrepFiltersComment, LineSlashStarIsComment) {
    EXPECT_TRUE(lci::line_is_comment_only("/* opening", LangId::Cpp));
    EXPECT_TRUE(
        lci::line_is_comment_only("   /* indented opener", LangId::Cpp));
}

TEST(GrepFiltersComment, StarSlashAnywhereDoesNotMakeAComment) {
    // The defect this task fixed: a line CONTAINING `*/` is not
    // comment-only unless the marker is the whole line. These are real
    // code (trailing comment, string literal) and must be KEPT.
    EXPECT_FALSE(
        lci::line_is_comment_only("int x = 1; /* note */", LangId::Cpp));
    EXPECT_FALSE(
        lci::line_is_comment_only("std::string s = \"*/\";", LangId::Cpp));
    // Accepted residual (chosen, not overlooked): prose that merely CLOSES
    // a block comment is kept — undecidable from one line, and the safe
    // direction is keep. Exactly `*/` alone is still a comment line.
    EXPECT_FALSE(lci::line_is_comment_only("done */", LangId::Cpp));
    EXPECT_FALSE(lci::line_is_comment_only("payload */ trailing", LangId::Cpp));
    EXPECT_TRUE(lci::line_is_comment_only("*/", LangId::Cpp));
}

TEST(GrepFiltersComment, PlainCodeIsNotComment) {
    EXPECT_FALSE(lci::line_is_comment_only("int x = 42;", LangId::Cpp));
    EXPECT_FALSE(lci::line_is_comment_only("    foo(\"//\", x);", LangId::Cpp));
    EXPECT_FALSE(lci::line_is_comment_only("string s = \"# not a comment\";",
                                           LangId::Cpp));
}

TEST(GrepFiltersComment, EmptyOrWhitespaceIsNotComment) {
    EXPECT_FALSE(lci::line_is_comment_only("", LangId::Cpp));
    EXPECT_FALSE(lci::line_is_comment_only("   ", LangId::Cpp));
    EXPECT_FALSE(lci::line_is_comment_only("\t\t", LangId::Cpp));
}

TEST(GrepFiltersComment, MultilineBlockBodyNotDetected) {
    // Known limitation: a line inside `/* ... */` that doesn't open with a
    // marker is NOT classified as a comment ("* more prose" and a
    // dereference like "*p = x" are the same shape on one line).
    EXPECT_FALSE(
        lci::line_is_comment_only("inside block comment", LangId::Cpp));
    EXPECT_FALSE(lci::line_is_comment_only(" * more prose", LangId::Cpp));
}

TEST(GrepFiltersTests, BasenameUnderscoreTestSuffix) {
    EXPECT_TRUE(lci::PathClassifier().is_test("src/foo_test.cpp"));
    EXPECT_TRUE(lci::PathClassifier().is_test("/abs/path/widget_test.go"));
    EXPECT_TRUE(lci::PathClassifier().is_test("module_test.py"));
}

TEST(GrepFiltersTests, BasenameDotTestOrSpec) {
    EXPECT_TRUE(lci::PathClassifier().is_test("src/foo.test.ts"));
    EXPECT_TRUE(lci::PathClassifier().is_test("src/foo.spec.js"));
}

TEST(GrepFiltersTests, BasenameTestPrefix) {
    EXPECT_TRUE(lci::PathClassifier().is_test("src/test_foo.py"));
    EXPECT_TRUE(lci::PathClassifier().is_test("src/test_widget.cpp"));
}

TEST(GrepFiltersTests, CapitalTestSuffix) {
    EXPECT_TRUE(lci::PathClassifier().is_test("src/FooTest.cpp"));
    EXPECT_TRUE(lci::PathClassifier().is_test("src/FooTests.cpp"));
    EXPECT_TRUE(lci::PathClassifier().is_test("BarTest.java"));
}

TEST(GrepFiltersTests, TestsDirectoryComponent) {
    EXPECT_TRUE(lci::PathClassifier().is_test("tests/foo.cpp"));
    EXPECT_TRUE(lci::PathClassifier().is_test("tests/sub/bar.cpp"));
    EXPECT_TRUE(lci::PathClassifier().is_test("/abs/path/tests/baz.cpp"));
    EXPECT_TRUE(lci::PathClassifier().is_test("test/foo.cpp"));
}

TEST(GrepFiltersTests, TestlikeButNotTest) {
    // Word "testing" in path but not as a directory component or marker.
    EXPECT_FALSE(lci::PathClassifier().is_test("src/testing_utils.cpp"));
    EXPECT_FALSE(lci::PathClassifier().is_test("src/protest_handler.cpp"));
    EXPECT_FALSE(lci::PathClassifier().is_test("src/contests.cpp"));
    // "Test" buried mid-stem (not a suffix) should not match.
    EXPECT_FALSE(lci::PathClassifier().is_test("src/TestHelper.cpp"));
}

TEST(GrepFiltersTests, PlainSourceFiles) {
    EXPECT_FALSE(lci::PathClassifier().is_test("src/foo.cpp"));
    EXPECT_FALSE(lci::PathClassifier().is_test("src/main.go"));
    EXPECT_FALSE(lci::PathClassifier().is_test("src/util.py"));
}

TEST(GrepFiltersApplyExcludeTests, FiltersTestPaths) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back({{"path", "src/foo.cpp"}, {"line", 10}});
    results.push_back({{"path", "src/foo_test.cpp"}, {"line", 5}});
    results.push_back({{"path", "tests/bar.cpp"}, {"line", 3}});
    results.push_back({{"path", "src/main.go"}, {"line", 1}});

    auto filtered = gf::apply_exclude_tests(results);
    ASSERT_EQ(filtered.size(), 2u);
    EXPECT_EQ(filtered[0]["path"].get<std::string>(), "src/foo.cpp");
    EXPECT_EQ(filtered[1]["path"].get<std::string>(), "src/main.go");
}

// The folders above the project say nothing about its files, and the project's
// own attributes count here as they do in the index.
TEST(GrepFiltersApplyExcludeTests, UsesTheRootAndTheAttributesOfTheProject) {
    std::string error;
    const auto attributes =
        PathAttrRegistry::with_config({}, {{"test", "checks/"}}, error);
    ASSERT_TRUE(error.empty()) << error;
    nlohmann::json results = nlohmann::json::array();
    for (const char* path :
         {"/home/tests/proj/src/Worktrees.cs", "/home/tests/proj/checks/a.go",
          "/home/tests/proj/tests/WorktreesTests.cs"}) {
        results.push_back({{"path", path}, {"line", 1}});
    }
    const auto kept = gf::apply_exclude_tests(
        results, PathClassifier(attributes), "/home/tests/proj");
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_EQ(kept[0]["path"], "/home/tests/proj/src/Worktrees.cs");
}

TEST(GrepFiltersApplyExcludeTests, EmptyInputProducesEmpty) {
    auto filtered = gf::apply_exclude_tests(nlohmann::json::array());
    EXPECT_TRUE(filtered.is_array());
    EXPECT_EQ(filtered.size(), 0u);
}

TEST(GrepFiltersApplyExcludeTests, AllTestPathsDropped) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back({{"path", "tests/a.cpp"}, {"line", 1}});
    results.push_back({{"path", "src/foo_test.cpp"}, {"line", 2}});
    auto filtered = gf::apply_exclude_tests(results);
    EXPECT_EQ(filtered.size(), 0u);
}

TEST(GrepFiltersApplyExcludeComments, UsesEmbeddedContext) {
    // When the result carries an embedded context block with the matching
    // line text, the helper inspects it without touching the disk. Build a
    // result whose match line begins with `//` and another that doesn't.
    nlohmann::json comment_row;
    comment_row["path"] = "/no/such/file.cpp";
    comment_row["line"] = 1;
    comment_row["context"] = {{"start_line", 1}, {"lines", {"// commented match"}}};

    nlohmann::json code_row;
    code_row["path"] = "/no/such/file.cpp";
    code_row["line"] = 2;
    code_row["context"] = {{"start_line", 2}, {"lines", {"int x = 1;"}}};

    nlohmann::json results = nlohmann::json::array({comment_row, code_row});
    auto filtered = gf::apply_exclude_comments(results);
    ASSERT_EQ(filtered.size(), 1u);
    EXPECT_EQ(filtered[0]["line"].get<int>(), 2);
}

TEST(GrepFiltersApplyExcludeComments, KeepsCodeLineContainingStarSlash) {
    // DATA LOSS regression pin: a line is comment-only only when it OPENS
    // with a comment marker. `int x = 1; /* note */` is real code with a
    // trailing comment and `std::string s = "*/";` carries the marker inside
    // a string literal. The pre-fix CLI heuristic classified ANY line
    // containing `*/` as comment-only and silently dropped both rows.
    auto make_row = [](int line, const std::string& text) {
        nlohmann::json row;
        row["path"] = "/no/such/file.cpp";
        row["line"] = line;
        row["context"] = {{"start_line", line}, {"lines", {text}}};
        return row;
    };
    nlohmann::json results = nlohmann::json::array(
        {make_row(1, "int x = 1; /* note */"),
         make_row(2, "std::string s = \"*/\";")});
    auto filtered = gf::apply_exclude_comments(results);
    ASSERT_EQ(filtered.size(), 2u)
        << "comment filter deleted real code lines containing `*/`";
}

TEST(GrepFiltersApplyExcludeComments, DropsLinesOpeningWithCommentMarker) {
    // Retained behavior guard (passes pre-fix): lines that OPEN with a
    // comment marker stay dropped. `#` is language-gated, so the hash row
    // uses a .py path where `#` unambiguously opens a comment.
    auto make_row = [](const std::string& path, int line,
                       const std::string& text) {
        nlohmann::json row;
        row["path"] = path;
        row["line"] = line;
        row["context"] = {{"start_line", line}, {"lines", {text}}};
        return row;
    };
    nlohmann::json results = nlohmann::json::array(
        {make_row("/no/such/a.cpp", 1, "// line comment"),
         make_row("/no/such/b.py", 2, "  # hash comment"),
         make_row("/no/such/c.cpp", 3, "/* block opener"),
         make_row("/no/such/d.cpp", 4, "*/"),
         make_row("/no/such/e.cpp", 5, "int kept = 1;")});
    auto filtered = gf::apply_exclude_comments(results);
    ASSERT_EQ(filtered.size(), 1u);
    EXPECT_EQ(filtered[0]["line"].get<int>(), 5);
}

TEST(GrepFiltersApplyExcludeComments, BlockCloseProseIsKeptResidual) {
    // ACCEPTED RESIDUAL, asserted so it reads as chosen, not overlooked: a
    // line that merely CONTAINS `*/` (closing a block comment opened on an
    // earlier line) is KEPT. Undecidable from one line without cross-line
    // state, and the trade is deliberately asymmetric — keeping a comment
    // line is noise; deleting a code line is a wrong answer.
    auto make_row = [](int line, const std::string& text) {
        nlohmann::json row;
        row["path"] = "/no/such/file.cpp";
        row["line"] = line;
        row["context"] = {{"start_line", line}, {"lines", {text}}};
        return row;
    };
    nlohmann::json results = nlohmann::json::array(
        {make_row(1, "done */"), make_row(2, " * more prose")});
    auto filtered = gf::apply_exclude_comments(results);
    ASSERT_EQ(filtered.size(), 2u)
        << "accepted residual: block-close/continuation prose is kept";
}

TEST(GrepFiltersApplyExcludeComments, AgreesWithSharedPredicate) {
    // Anti-drift pin: the CLI filter and the MCP-side shared predicate
    // (lci::line_is_comment_only) must agree line-for-line on the same
    // input, so the two paths cannot diverge again.
    const std::vector<std::string> lines = {
        "// line comment",
        "   // indented",
        "# hash comment",
        "#include <vector>",
        "/* block opener",
        "int x = 1; /* note */",
        "std::string s = \"*/\";",
        "done */",
        "*/",
        " * more prose",
        "int plain = 42;",
        "",
    };
    const std::string path = "/no/such/file.py";
    nlohmann::json results = nlohmann::json::array();
    for (size_t i = 0; i < lines.size(); ++i) {
        nlohmann::json row;
        row["path"] = path;
        row["line"] = static_cast<int>(i + 1);
        row["context"] = {{"start_line", static_cast<int>(i + 1)},
                          {"lines", {lines[i]}}};
        results.push_back(std::move(row));
    }
    auto filtered = gf::apply_exclude_comments(results);
    std::set<int> kept_lines;
    for (const auto& row : filtered) {
        kept_lines.insert(row["line"].get<int>());
    }
    const LangId lang = language_info_for_path(path).language;
    for (size_t i = 0; i < lines.size(); ++i) {
        bool expect_kept = !lci::line_is_comment_only(lines[i], lang);
        EXPECT_EQ(kept_lines.contains(static_cast<int>(i + 1)), expect_kept)
            << "CLI filter disagrees with lci::line_is_comment_only on: "
            << lines[i];
    }
}

TEST(GrepFiltersWidenContext, ZeroIsPassthrough) {
    nlohmann::json input = nlohmann::json::array();
    input.push_back({{"path", "/anything"}, {"line", 1}});
    auto out = gf::widen_context_blocks(input, 0);
    EXPECT_EQ(out, input);
}

TEST(GrepFiltersWidenContext, ReadsLinesFromDisk) {
    namespace fs = std::filesystem;
    auto tmp = fs::temp_directory_path() / "lci_grep_widen_test.txt";
    {
        std::ofstream out(tmp);
        out << "line1\nline2\nline3\nline4\nline5\n";
    }

    nlohmann::json results = nlohmann::json::array();
    nlohmann::json row;
    row["path"] = tmp.string();
    row["line"] = 3;
    row["context"] = nlohmann::json::object();
    results.push_back(row);

    auto widened = gf::widen_context_blocks(results, 1);
    ASSERT_EQ(widened.size(), 1u);
    auto& ctx = widened[0]["context"];
    EXPECT_EQ(ctx["start_line"].get<int>(), 2);
    EXPECT_EQ(ctx["end_line"].get<int>(), 4);
    ASSERT_EQ(ctx["lines"].size(), 3u);
    EXPECT_EQ(ctx["lines"][0].get<std::string>(), "line2");
    EXPECT_EQ(ctx["lines"][1].get<std::string>(), "line3");
    EXPECT_EQ(ctx["lines"][2].get<std::string>(), "line4");
    ASSERT_EQ(ctx["matched_lines"].size(), 1u);
    EXPECT_EQ(ctx["matched_lines"][0].get<int>(), 3);

    fs::remove(tmp);
}

TEST(GrepFiltersWidenContext, ClampsStartToOne) {
    namespace fs = std::filesystem;
    auto tmp = fs::temp_directory_path() / "lci_grep_widen_clamp_test.txt";
    {
        std::ofstream out(tmp);
        out << "first\nsecond\nthird\n";
    }

    nlohmann::json results = nlohmann::json::array();
    nlohmann::json row;
    row["path"] = tmp.string();
    row["line"] = 1;
    results.push_back(row);

    auto widened = gf::widen_context_blocks(results, 5);
    ASSERT_EQ(widened.size(), 1u);
    auto& ctx = widened[0]["context"];
    EXPECT_EQ(ctx["start_line"].get<int>(), 1);
    // `to` was 6 but file has only 3 lines — end_line should reflect what we read.
    EXPECT_EQ(ctx["end_line"].get<int>(), 3);
    EXPECT_EQ(ctx["lines"].size(), 3u);

    fs::remove(tmp);
}

TEST(GrepFiltersWidenContext, MissingFileLeavesRowUnchanged) {
    nlohmann::json results = nlohmann::json::array();
    nlohmann::json row;
    row["path"] = "/no/such/file/should/exist.cpp";
    row["line"] = 1;
    row["context"] = {{"sentinel", "unchanged"}};
    results.push_back(row);

    auto widened = gf::widen_context_blocks(results, 3);
    ASSERT_EQ(widened.size(), 1u);
    EXPECT_EQ(widened[0]["context"]["sentinel"].get<std::string>(), "unchanged");
}

// -- symbol_filters tests -----------------------------------------------------

namespace sf = ::lci::cli::symbol_filters;

TEST(SymbolFiltersIsGlob, DetectsStar) {
    EXPECT_TRUE(sf::is_glob_pattern("*.cpp"));
    EXPECT_TRUE(sf::is_glob_pattern("src/*.h"));
}

TEST(SymbolFiltersIsGlob, DetectsQuestionMark) {
    EXPECT_TRUE(sf::is_glob_pattern("foo.?pp"));
}

TEST(SymbolFiltersIsGlob, DetectsCharClass) {
    EXPECT_TRUE(sf::is_glob_pattern("foo.[ch]pp"));
}

TEST(SymbolFiltersIsGlob, BareSubstringIsNotGlob) {
    EXPECT_FALSE(sf::is_glob_pattern("commands.cpp"));
    EXPECT_FALSE(sf::is_glob_pattern("src/cli"));
    EXPECT_FALSE(sf::is_glob_pattern(""));
}

TEST(SymbolFiltersGlobMatch, StarDoesNotCrossSlash) {
    EXPECT_TRUE(lci::glob_match_segment("*.cpp", "main.cpp"));
    EXPECT_FALSE(lci::glob_match_segment("*.cpp", "src/main.cpp"));
}

TEST(SymbolFiltersGlobMatch, QuestionMarkMatchesOneNonSlash) {
    EXPECT_TRUE(lci::glob_match_segment("foo.?pp", "foo.cpp"));
    EXPECT_TRUE(lci::glob_match_segment("foo.?pp", "foo.hpp"));
    EXPECT_FALSE(lci::glob_match_segment("foo.?pp", "foo.pp"));
    EXPECT_FALSE(lci::glob_match_segment("foo.??", "foo./x"));
}

TEST(SymbolFiltersGlobMatch, ExactMatch) {
    EXPECT_TRUE(lci::glob_match_segment("commands.cpp", "commands.cpp"));
    EXPECT_FALSE(lci::glob_match_segment("commands.cpp", "commands.h"));
}

TEST(SymbolFiltersGlobMatch, EmptyPatternMatchesEmptyOnly) {
    EXPECT_TRUE(lci::glob_match_segment("", ""));
    EXPECT_FALSE(lci::glob_match_segment("", "anything"));
}

TEST(SymbolFiltersGlobMatch, TrailingStar) {
    EXPECT_TRUE(lci::glob_match_segment("foo*", "foobar"));
    EXPECT_TRUE(lci::glob_match_segment("foo*", "foo"));
    EXPECT_FALSE(lci::glob_match_segment("foo*", "foo/bar"));
}

TEST(SymbolFiltersGlobMatch, LeadingStar) {
    EXPECT_TRUE(lci::glob_match_segment("*foo", "barfoo"));
    EXPECT_TRUE(lci::glob_match_segment("*foo", "foo"));
    EXPECT_FALSE(lci::glob_match_segment("*foo", "bar/foo"));
}

TEST(SymbolFiltersGlobPathOrBasename, FullPathHit) {
    EXPECT_TRUE(lci::glob_match_path_or_basename("src/cli/*.cpp",
                                                 "src/cli/commands.cpp"));
}

TEST(SymbolFiltersGlobPathOrBasename, BasenameFallback) {
    // *.cpp will not match a path with a slash, but matches the basename.
    EXPECT_TRUE(lci::glob_match_path_or_basename("*.cpp",
                                                 "src/cli/commands.cpp"));
}

TEST(SymbolFiltersGlobPathOrBasename, NoMatchReturnsFalse) {
    EXPECT_FALSE(lci::glob_match_path_or_basename("*.go",
                                                  "src/cli/commands.cpp"));
}

TEST(SymbolFiltersSort, EmptyKeyIsPassthrough) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back({{"name", "z"}});
    arr.push_back({{"name", "a"}});
    auto out = sf::sort_symbols(arr, "");
    EXPECT_EQ(out[0]["name"].get<std::string>(), "z");
    EXPECT_EQ(out[1]["name"].get<std::string>(), "a");
}

TEST(SymbolFiltersSort, NameAscending) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back({{"name", "zebra"}});
    arr.push_back({{"name", "apple"}});
    arr.push_back({{"name", "mango"}});
    auto out = sf::sort_symbols(arr, "name");
    EXPECT_EQ(out[0]["name"].get<std::string>(), "apple");
    EXPECT_EQ(out[1]["name"].get<std::string>(), "mango");
    EXPECT_EQ(out[2]["name"].get<std::string>(), "zebra");
}

TEST(SymbolFiltersSort, ComplexityDescending) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back({{"name", "a"}, {"complexity", 3}});
    arr.push_back({{"name", "b"}, {"complexity", 10}});
    arr.push_back({{"name", "c"}, {"complexity", 5}});
    auto out = sf::sort_symbols(arr, "complexity");
    EXPECT_EQ(out[0]["name"].get<std::string>(), "b");
    EXPECT_EQ(out[1]["name"].get<std::string>(), "c");
    EXPECT_EQ(out[2]["name"].get<std::string>(), "a");
}

TEST(SymbolFiltersSort, RefsDescendingIsSumOfIncomingPlusOutgoing) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back({{"name", "a"}, {"incoming_refs", 1}, {"outgoing_refs", 2}});
    arr.push_back({{"name", "b"}, {"incoming_refs", 5}, {"outgoing_refs", 5}});
    arr.push_back({{"name", "c"}, {"incoming_refs", 10}});
    auto out = sf::sort_symbols(arr, "refs");
    EXPECT_EQ(out[0]["name"].get<std::string>(), "b");  // 10
    EXPECT_EQ(out[1]["name"].get<std::string>(), "c");  // 10 (tie, stable)
    EXPECT_EQ(out[2]["name"].get<std::string>(), "a");  // 3
}

TEST(SymbolFiltersSort, LineAscendingThenFile) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back({{"name", "a"}, {"file", "z.cpp"}, {"line", 5}});
    arr.push_back({{"name", "b"}, {"file", "a.cpp"}, {"line", 100}});
    arr.push_back({{"name", "c"}, {"file", "a.cpp"}, {"line", 1}});
    auto out = sf::sort_symbols(arr, "line");
    EXPECT_EQ(out[0]["name"].get<std::string>(), "c");  // a.cpp:1
    EXPECT_EQ(out[1]["name"].get<std::string>(), "b");  // a.cpp:100
    EXPECT_EQ(out[2]["name"].get<std::string>(), "a");  // z.cpp:5
}

TEST(SymbolFiltersSort, ParamsDescending) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back({{"name", "a"}, {"parameter_count", 1}});
    arr.push_back({{"name", "b"}, {"parameter_count", 7}});
    arr.push_back({{"name", "c"}, {"parameter_count", 3}});
    auto out = sf::sort_symbols(arr, "params");
    EXPECT_EQ(out[0]["name"].get<std::string>(), "b");
    EXPECT_EQ(out[1]["name"].get<std::string>(), "c");
    EXPECT_EQ(out[2]["name"].get<std::string>(), "a");
}

TEST(SymbolFiltersSort, UnknownKeyFallsBackToName) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back({{"name", "z"}});
    arr.push_back({{"name", "a"}});
    auto out = sf::sort_symbols(arr, "fizzbuzz");
    EXPECT_EQ(out[0]["name"].get<std::string>(), "a");
    EXPECT_EQ(out[1]["name"].get<std::string>(), "z");
}

TEST(SymbolFiltersSort, StableForEqualKeys) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back({{"name", "first"}, {"complexity", 5}});
    arr.push_back({{"name", "second"}, {"complexity", 5}});
    arr.push_back({{"name", "third"}, {"complexity", 5}});
    auto out = sf::sort_symbols(arr, "complexity");
    EXPECT_EQ(out[0]["name"].get<std::string>(), "first");
    EXPECT_EQ(out[1]["name"].get<std::string>(), "second");
    EXPECT_EQ(out[2]["name"].get<std::string>(), "third");
}

TEST(SymbolFiltersMaxLimit, ZeroIsPassthrough) {
    nlohmann::json arr = nlohmann::json::array();
    for (int i = 0; i < 5; ++i) {
        arr.push_back({{"name", std::to_string(i)}});
    }
    auto out = sf::apply_max_limit(arr, 0);
    EXPECT_EQ(out.size(), 5u);
}

TEST(SymbolFiltersMaxLimit, NegativeIsPassthrough) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back({{"name", "x"}});
    auto out = sf::apply_max_limit(arr, -1);
    EXPECT_EQ(out.size(), 1u);
}

TEST(SymbolFiltersMaxLimit, TruncatesToMax) {
    nlohmann::json arr = nlohmann::json::array();
    for (int i = 0; i < 10; ++i) {
        arr.push_back({{"name", std::to_string(i)}});
    }
    auto out = sf::apply_max_limit(arr, 3);
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[0]["name"].get<std::string>(), "0");
    EXPECT_EQ(out[2]["name"].get<std::string>(), "2");
}

TEST(SymbolFiltersMaxLimit, MaxLargerThanInputIsPassthrough) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back({{"name", "a"}});
    arr.push_back({{"name", "b"}});
    auto out = sf::apply_max_limit(arr, 100);
    EXPECT_EQ(out.size(), 2u);
}

// ---------------------------------------------------------------------------
// name aggregation (inspect Callers/Callees rendering)
// ---------------------------------------------------------------------------

TEST(NameAggregation, DuplicatesCollapseWithCounts) {
    std::vector<std::string> names = {"fit", "predict", "fit", "fit"};
    // Discrimination: raw joining would repeat "fit" three times.
    EXPECT_EQ(format_aggregated_names(names),
              "fit x3, predict  (2 unique / 4 total)");
}

TEST(NameAggregation, TestCallersDemotedBelowProduction) {
    std::vector<std::string> names = {"test_alpha", "test_alpha", "test_alpha",
                                      "fit"};
    // test_* loses to production even at higher frequency.
    EXPECT_EQ(format_aggregated_names(names),
              "fit, test_alpha x3  (2 unique / 4 total)");
}

TEST(NameAggregation, CapAppendsRemainderAndTotals) {
    std::vector<std::string> names;
    for (int i = 0; i < 30; ++i) names.push_back("f" + std::to_string(i));
    auto out = format_aggregated_names(names, 25);
    EXPECT_NE(out.find("+5 more"), std::string::npos);
    EXPECT_NE(out.find("(30 unique / 30 total)"), std::string::npos);
}

TEST(NameAggregation, ShortUniqueListRendersPlain) {
    std::vector<std::string> names = {"alpha", "beta"};
    EXPECT_EQ(format_aggregated_names(names), "alpha, beta");
}

// ---------------------------------------------------------------------------
// tree_formatter helpers
// ---------------------------------------------------------------------------

namespace tf = ::lci::cli::tree_formatter;

namespace {

// Builds a small canonical tree response shape:
//
//   main (depth=0, file=src/a.cpp:10)
//   ├─ helper (depth=1, file=src/a.cpp:20)
//   │   └─ inner (depth=2, file=src/b.cpp:5)
//   └─ other  (depth=1, file=src/a.cpp:30)
//
// Matches /tree's output (server.cpp:984-989). `complexity` and
// `lines_of_code` are stamped only on `helper` to exercise the partial
// metrics annotation path.
nlohmann::json make_sample_tree() {
    auto inner = nlohmann::json{
        {"name", "inner"}, {"line", 5}, {"depth", 2},
        {"file_path", "src/b.cpp"}, {"children", nlohmann::json::array()}};
    auto helper = nlohmann::json{
        {"name", "helper"}, {"line", 20}, {"depth", 1},
        {"file_path", "src/a.cpp"}, {"complexity", 7}, {"lines_of_code", 12},
        {"children", nlohmann::json::array({inner})}};
    auto other = nlohmann::json{
        {"name", "other"}, {"line", 30}, {"depth", 1},
        {"file_path", "src/a.cpp"}, {"children", nlohmann::json::array()}};
    auto root = nlohmann::json{
        {"name", "main"}, {"line", 10}, {"depth", 0},
        {"file_path", "src/a.cpp"},
        {"children", nlohmann::json::array({helper, other})}};
    return nlohmann::json{
        {"root", root}, {"root_function", "main"}, {"max_depth", 5},
        {"total_nodes", 3}};
}

}  // namespace

// -- node_annotations ---------------------------------------------------------

TEST(TreeFormatterAnnotations, ShowLinesEmitsBracketedFileColonLine) {
    nlohmann::json node = {{"name", "f"}, {"line", 42},
                           {"file_path", "src/x.cpp"}};
    tf::Options opts;
    opts.show_lines = true;
    EXPECT_EQ(tf::node_annotations(node, opts), " [src/x.cpp:42]");
}

TEST(TreeFormatterAnnotations, ShowLinesEmptyWhenLineZero) {
    nlohmann::json node = {{"name", "f"}, {"line", 0},
                           {"file_path", "src/x.cpp"}};
    tf::Options opts;
    opts.show_lines = true;
    EXPECT_EQ(tf::node_annotations(node, opts), "");
}

TEST(TreeFormatterAnnotations, MetricsBothFields) {
    nlohmann::json node = {{"name", "f"}, {"complexity", 5},
                           {"lines_of_code", 20}};
    tf::Options opts;
    opts.metrics = true;
    EXPECT_EQ(tf::node_annotations(node, opts), " (complexity:5, lines:20)");
}

TEST(TreeFormatterAnnotations, MetricsOnlyComplexity) {
    nlohmann::json node = {{"name", "f"}, {"complexity", 5}};
    tf::Options opts;
    opts.metrics = true;
    EXPECT_EQ(tf::node_annotations(node, opts), " (complexity:5)");
}

TEST(TreeFormatterAnnotations, MetricsOnlyLinesOfCode) {
    nlohmann::json node = {{"name", "f"}, {"lines_of_code", 12}};
    tf::Options opts;
    opts.metrics = true;
    EXPECT_EQ(tf::node_annotations(node, opts), " (lines:12)");
}

TEST(TreeFormatterAnnotations, MetricsOmittedWhenZero) {
    nlohmann::json node = {{"name", "f"}, {"complexity", 0},
                           {"lines_of_code", 0}};
    tf::Options opts;
    opts.metrics = true;
    EXPECT_EQ(tf::node_annotations(node, opts), "");
}

TEST(TreeFormatterAnnotations, ComposableShowLinesPlusMetrics) {
    nlohmann::json node = {{"name", "f"}, {"line", 42},
                           {"file_path", "src/x.cpp"}, {"complexity", 3},
                           {"lines_of_code", 8}};
    tf::Options opts;
    opts.show_lines = true;
    opts.metrics = true;
    EXPECT_EQ(tf::node_annotations(node, opts),
              " [src/x.cpp:42] (complexity:3, lines:8)");
}

TEST(TreeFormatterAnnotations, EmptyWhenNoFlagsSet) {
    nlohmann::json node = {{"name", "f"}, {"line", 42},
                           {"file_path", "src/x.cpp"}, {"complexity", 5}};
    tf::Options opts;
    EXPECT_EQ(tf::node_annotations(node, opts), "");
}

// -- format_compact -----------------------------------------------------------

TEST(TreeFormatterCompact, LinearChainJoinedWithArrow) {
    auto tree = make_sample_tree();
    std::string out = tf::format_compact(tree);
    // Mirrors Go's collectCompactParts (tree_formatter.go:204): recurse
    // into the first child fully, then append `(+N more)` for the
    // remaining siblings of the current level. For the sample tree:
    //   main -> first child helper -> first child inner (no children) ->
    //   then since main has 1 extra sibling -> "(+1 more)".
    // UTF-8 arrow `→` = e2 86 92.
    EXPECT_EQ(out, "main \xe2\x86\x92 helper \xe2\x86\x92 inner "
                   "\xe2\x86\x92 (+1 more)");
}

TEST(TreeFormatterCompact, EmptyTreeReturnsEmpty) {
    nlohmann::json empty = nlohmann::json::object();
    EXPECT_EQ(tf::format_compact(empty), "");
}

TEST(TreeFormatterCompact, SingleNodeNoChildren) {
    nlohmann::json tree = {
        {"root", {{"name", "solo"}, {"children", nlohmann::json::array()}}},
        {"root_function", "solo"}};
    EXPECT_EQ(tf::format_compact(tree), "solo");
}

TEST(TreeFormatterCompact, MultipleSiblingsOnlyFirstFollowed) {
    nlohmann::json tree = {
        {"root",
         {{"name", "r"},
          {"children",
           nlohmann::json::array(
               {{{"name", "a"}, {"children", nlohmann::json::array()}},
                {{"name", "b"}, {"children", nlohmann::json::array()}},
                {{"name", "c"}, {"children", nlohmann::json::array()}}})}}}};
    // Linear follow + sibling count for the others.
    EXPECT_EQ(tf::format_compact(tree), "r \xe2\x86\x92 a \xe2\x86\x92 "
                                         "(+2 more)");
}

// -- format_text --------------------------------------------------------------

TEST(TreeFormatterText, IncludesHeaderAndRootFunction) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Text;
    std::string out = tf::format_text(tree, opts);
    EXPECT_NE(out.find("Function tree for 'main'"), std::string::npos);
    EXPECT_NE(out.find("Total nodes: 3"), std::string::npos);
    EXPECT_NE(out.find("Max depth: 5"), std::string::npos);
}

TEST(TreeFormatterText, NamesTheCallsThatAreNotShown) {
    auto tree = make_sample_tree();
    tree["root"]["unplaced_calls"] = {"fill", "load"};
    tree["root"]["children"][0]["below_max_depth"] = {"deep"};
    tree["other_definitions"] = {"src/z.cpp:7"};
    for (const auto mode : {tf::Mode::Text, tf::Mode::Agent}) {
        tf::Options opts;
        opts.mode = mode;
        const std::string out = tf::format_tree(tree, opts);
        EXPECT_NE(out.find("not known): fill, load\n"), std::string::npos) << out;
        EXPECT_NE(out.find("below --max-depth): deep\n"), std::string::npos)
            << out;
        EXPECT_NE(out.find("src/z.cpp:7"), std::string::npos) << out;
    }
    EXPECT_NE(tf::format_compact(tree).find("3 calls not shown"),
              std::string::npos);
}

TEST(TreeFormatterText, RootGlyphIsRightArrow) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Text;
    std::string out = tf::format_text(tree, opts);
    // Root line uses `→ ` glyph (UTF-8: e2 86 92 + space).
    EXPECT_NE(out.find("\xe2\x86\x92 main"), std::string::npos);
}

TEST(TreeFormatterText, BranchGlyphsForChildren) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Text;
    std::string out = tf::format_text(tree, opts);
    // `helper` is the first of two siblings -> `├─→`. `other` is last
    // -> `└─→`.
    EXPECT_NE(out.find("\xe2\x94\x9c\xe2\x94\x80\xe2\x86\x92 helper"),
              std::string::npos);
    EXPECT_NE(out.find("\xe2\x94\x94\xe2\x94\x80\xe2\x86\x92 other"),
              std::string::npos);
}

TEST(TreeFormatterText, ShowLinesAddsBracketedAnnotation) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Text;
    opts.show_lines = true;
    std::string out = tf::format_text(tree, opts);
    EXPECT_NE(out.find("main [src/a.cpp:10]"), std::string::npos);
    EXPECT_NE(out.find("helper [src/a.cpp:20]"), std::string::npos);
    EXPECT_NE(out.find("inner [src/b.cpp:5]"), std::string::npos);
}

TEST(TreeFormatterText, MetricsAddsComplexityAnnotation) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Text;
    opts.metrics = true;
    std::string out = tf::format_text(tree, opts);
    // `helper` is the only node with metrics in the sample tree.
    EXPECT_NE(out.find("helper (complexity:7, lines:12)"), std::string::npos);
    // No metrics annotation for nodes without complexity/lines_of_code:
    // they should still emit `(depth=N)` from the depth tag, but not a
    // metrics block. Confirm the metrics segment specifically is absent.
    EXPECT_EQ(out.find("inner (complexity"), std::string::npos);
    EXPECT_EQ(out.find("inner (lines:"), std::string::npos);
}

TEST(TreeFormatterText, DepthTagAppendedToEveryNode) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Text;
    std::string out = tf::format_text(tree, opts);
    EXPECT_NE(out.find("main (depth=0)"), std::string::npos);
    EXPECT_NE(out.find("helper (depth=1)"), std::string::npos);
    EXPECT_NE(out.find("other (depth=1)"), std::string::npos);
    EXPECT_NE(out.find("inner (depth=2)"), std::string::npos);
}

TEST(TreeFormatterText, EmptyTreeReturnsPlaceholder) {
    nlohmann::json empty = nlohmann::json::object();
    tf::Options opts;
    opts.mode = tf::Mode::Text;
    EXPECT_EQ(tf::format_text(empty, opts), "No tree data available\n");
}

// -- agent mode (ASCII-only) --------------------------------------------------

TEST(TreeFormatterAgent, NoUnicodeBoxDrawingChars) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Agent;
    std::string out = tf::format_text(tree, opts);
    // No box-drawing chars or arrows should appear.
    EXPECT_EQ(out.find("\xe2\x86\x92"), std::string::npos)
        << "agent mode must not emit `→` arrows";
    EXPECT_EQ(out.find("\xe2\x94\x9c"), std::string::npos)
        << "agent mode must not emit `├` branch chars";
    EXPECT_EQ(out.find("\xe2\x94\x94"), std::string::npos)
        << "agent mode must not emit `└` branch chars";
    EXPECT_EQ(out.find("\xe2\x94\x82"), std::string::npos)
        << "agent mode must not emit `│` continuation bars";
}

TEST(TreeFormatterAgent, NodesIndentedByTwoSpacesPerLevel) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Agent;
    std::string out = tf::format_text(tree, opts);
    // Root: no indent. Depth-1 children: 2-space indent. Depth-2: 4 spaces.
    EXPECT_NE(out.find("\nmain "), std::string::npos);
    EXPECT_NE(out.find("\n  helper"), std::string::npos);
    EXPECT_NE(out.find("\n    inner"), std::string::npos);
    EXPECT_NE(out.find("\n  other"), std::string::npos);
}

TEST(TreeFormatterAgent, ComposableWithShowLinesAndMetrics) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Agent;
    opts.show_lines = true;
    opts.metrics = true;
    std::string out = tf::format_text(tree, opts);
    // helper has both file/line and metrics in our sample.
    EXPECT_NE(out.find("helper [src/a.cpp:20] (complexity:7, lines:12)"),
              std::string::npos);
    // inner has only file/line (no metrics in sample).
    EXPECT_NE(out.find("inner [src/b.cpp:5]"), std::string::npos);
    // Confirm still ASCII-only.
    EXPECT_EQ(out.find("\xe2\x86\x92"), std::string::npos);
}

// -- format_tree dispatcher ---------------------------------------------------

TEST(TreeFormatterDispatch, CompactModeGoesThroughFormatCompact) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Compact;
    std::string out = tf::format_tree(tree, opts);
    // Compact mode emits a single line ending with newline.
    EXPECT_NE(out.find("main \xe2\x86\x92 helper"), std::string::npos);
    EXPECT_EQ(out.back(), '\n');
    // No tree header in compact mode.
    EXPECT_EQ(out.find("Function tree for"), std::string::npos);
}

TEST(TreeFormatterDispatch, TextModeGoesThroughFormatText) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Text;
    std::string out = tf::format_tree(tree, opts);
    EXPECT_NE(out.find("Function tree for 'main'"), std::string::npos);
}

TEST(TreeFormatterDispatch, AgentModeGoesThroughFormatTextAgent) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Agent;
    std::string out = tf::format_tree(tree, opts);
    EXPECT_NE(out.find("Function tree for 'main'"), std::string::npos);
    // ASCII-only.
    EXPECT_EQ(out.find("\xe2\x86\x92"), std::string::npos);
}

// -- max_depth client-side cutoff --------------------------------------------

TEST(TreeFormatterText, MaxDepthCutsOffDeeperNodes) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Text;
    opts.max_depth = 1;
    std::string out = tf::format_text(tree, opts);
    EXPECT_NE(out.find("main"), std::string::npos);
    EXPECT_NE(out.find("helper"), std::string::npos);
    EXPECT_NE(out.find("other"), std::string::npos);
    EXPECT_EQ(out.find("inner"), std::string::npos)
        << "max_depth=1 must not emit depth-2 nodes";
}

TEST(TreeFormatterText, MaxDepthZeroMeansNoCutoff) {
    auto tree = make_sample_tree();
    tf::Options opts;
    opts.mode = tf::Mode::Text;
    opts.max_depth = 0;
    std::string out = tf::format_text(tree, opts);
    // All four nodes appear.
    EXPECT_NE(out.find("inner"), std::string::npos);
}

// -- query_parser tests -------------------------------------------------------
//
// Pure parsing/filtering logic; no server needed. Covers the four directives
// (`file:`, `kind:`, `symbol:`, `-term`), the bare-term passthrough, and the
// JSON post-filter helpers that consume the server's `/search` shape.

namespace qp = ::lci::cli::query_parser;

TEST(QueryParserParse, BareTermsHaveNoDirectives) {
    auto p = qp::parse("auth login");
    EXPECT_EQ(p.content_query, "auth login");
    EXPECT_TRUE(p.empty_directives());
    EXPECT_TRUE(p.file_glob.empty());
    EXPECT_TRUE(p.kinds.empty());
    EXPECT_TRUE(p.symbols.empty());
    EXPECT_TRUE(p.exclusions.empty());
}

TEST(QueryParserParse, EmptyQueryProducesEmptyParse) {
    auto p = qp::parse("");
    EXPECT_TRUE(p.content_query.empty());
    EXPECT_TRUE(p.empty_directives());
}

TEST(QueryParserParse, FileDirectiveExtracted) {
    auto p = qp::parse("file:*.cpp auth");
    EXPECT_EQ(p.file_glob, "*.cpp");
    EXPECT_EQ(p.content_query, "auth");
}

TEST(QueryParserParse, FileDirectiveLastWriteWins) {
    auto p = qp::parse("file:*.cpp file:*.hpp auth");
    EXPECT_EQ(p.file_glob, "*.hpp");
    EXPECT_EQ(p.content_query, "auth");
}

TEST(QueryParserParse, KindDirectiveExtracted) {
    auto p = qp::parse("kind:function Request");
    ASSERT_EQ(p.kinds.size(), 1u);
    EXPECT_EQ(p.kinds[0], "function");
    EXPECT_EQ(p.content_query, "Request");
}

TEST(QueryParserParse, MultipleKindDirectivesPreserved) {
    auto p = qp::parse("kind:function kind:method auth");
    ASSERT_EQ(p.kinds.size(), 2u);
    EXPECT_EQ(p.kinds[0], "function");
    EXPECT_EQ(p.kinds[1], "method");
}

TEST(QueryParserParse, SymbolDirectiveExtracted) {
    auto p = qp::parse("symbol:Request -test");
    ASSERT_EQ(p.symbols.size(), 1u);
    EXPECT_EQ(p.symbols[0], "Request");
    ASSERT_EQ(p.exclusions.size(), 1u);
    EXPECT_EQ(p.exclusions[0], "test");
    EXPECT_TRUE(p.content_query.empty());
}

TEST(QueryParserParse, ExclusionExtracted) {
    auto p = qp::parse("auth -deprecated -legacy");
    EXPECT_EQ(p.content_query, "auth");
    ASSERT_EQ(p.exclusions.size(), 2u);
    EXPECT_EQ(p.exclusions[0], "deprecated");
    EXPECT_EQ(p.exclusions[1], "legacy");
}

TEST(QueryParserParse, BareDashIsContent) {
    // A lone "-" is too ambiguous to treat as exclusion (no term to drop).
    // Keeping it as a content token avoids silently swallowing user input.
    auto p = qp::parse("- foo");
    EXPECT_EQ(p.content_query, "- foo");
    EXPECT_TRUE(p.exclusions.empty());
}

TEST(QueryParserParse, UnknownColonPrefixIsContent) {
    // `http://example` should NOT be misclassified as the unknown `http:`
    // directive; it's a literal substring users want to find.
    auto p = qp::parse("http://example");
    EXPECT_EQ(p.content_query, "http://example");
    EXPECT_TRUE(p.empty_directives());
}

TEST(QueryParserParse, MultipleDirectivesComposeWithBareTerms) {
    auto p = qp::parse("file:*.cpp kind:function symbol:Handler -test auth");
    EXPECT_EQ(p.file_glob, "*.cpp");
    ASSERT_EQ(p.kinds.size(), 1u);
    EXPECT_EQ(p.kinds[0], "function");
    ASSERT_EQ(p.symbols.size(), 1u);
    EXPECT_EQ(p.symbols[0], "Handler");
    ASSERT_EQ(p.exclusions.size(), 1u);
    EXPECT_EQ(p.exclusions[0], "test");
    EXPECT_EQ(p.content_query, "auth");
}

TEST(QueryParserParse, DirectiveOnlyQueryHasEmptyContent) {
    auto p = qp::parse("file:*.cpp kind:function");
    EXPECT_EQ(p.content_query, "");
    EXPECT_FALSE(p.empty_directives());
}

TEST(QueryParserParse, MultipleSpacesCollapse) {
    auto p = qp::parse("  auth   login  ");
    EXPECT_EQ(p.content_query, "auth login");
}

TEST(QueryParserGlob, StarMatchesAnyChars) {
    EXPECT_TRUE(qp::glob_match("*.cpp", "search.cpp"));
    EXPECT_TRUE(qp::glob_match("*.cpp", ".cpp"));
    EXPECT_FALSE(qp::glob_match("*.cpp", "search.hpp"));
}

TEST(QueryParserGlob, QuestionMatchesOneChar) {
    EXPECT_TRUE(qp::glob_match("a?c", "abc"));
    EXPECT_FALSE(qp::glob_match("a?c", "ac"));
    EXPECT_FALSE(qp::glob_match("a?c", "abbc"));
}

TEST(QueryParserGlob, MixedStarAndLiterals) {
    EXPECT_TRUE(qp::glob_match("src/*/main.cpp", "src/cli/main.cpp"));
    EXPECT_TRUE(qp::glob_match("*test*", "auth_test_helper"));
    EXPECT_FALSE(qp::glob_match("src/*/main.cpp", "src/main.cpp"));
}

TEST(QueryParserGlob, PathsWithoutSlashMatchBasename) {
    EXPECT_TRUE(qp::path_matches_glob("*.cpp",
                                      "/abs/path/src/cli/search.cpp"));
    EXPECT_FALSE(qp::path_matches_glob("*.cpp",
                                       "/abs/path/src/cli/search.hpp"));
}

TEST(QueryParserGlob, PathsWithSlashMatchFullPath) {
    EXPECT_TRUE(qp::path_matches_glob("src/*/search.cpp",
                                      "src/cli/search.cpp"));
    EXPECT_FALSE(qp::path_matches_glob("src/*/search.cpp",
                                       "tests/cli/search.cpp"));
}

TEST(QueryParserGlob, EmptyPatternMatchesEverything) {
    EXPECT_TRUE(qp::path_matches_glob("", "anything.cpp"));
    EXPECT_TRUE(qp::path_matches_glob("", ""));
}

// -- Filter helpers (JSON post-filtering) -------------------------------------

namespace {
nlohmann::json make_result(const std::string& path, const std::string& match,
                           const std::string& block_type = "",
                           const std::string& block_name = "") {
    nlohmann::json r;
    r["path"] = path;
    r["match"] = match;
    r["line"] = 1;
    nlohmann::json ctx;
    ctx["block_type"] = block_type;
    ctx["block_name"] = block_name;
    r["context"] = ctx;
    return r;
}
}  // namespace

TEST(QueryParserFilters, FileFilterDropsNonMatching) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("src/cli/search.cpp", "auth"));
    results.push_back(make_result("src/cli/search.hpp", "auth"));
    results.push_back(make_result("tests/cli/search.cpp", "auth"));

    auto filtered = qp::apply_file_filter(results, "*.cpp");
    EXPECT_EQ(filtered.size(), 2u);
    EXPECT_EQ(filtered[0].value("path", ""), "src/cli/search.cpp");
    EXPECT_EQ(filtered[1].value("path", ""), "tests/cli/search.cpp");
}

TEST(QueryParserFilters, FileFilterPathGlob) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("src/cli/search.cpp", "auth"));
    results.push_back(make_result("src/server/server.cpp", "auth"));
    results.push_back(make_result("tests/cli/foo.cpp", "auth"));

    auto filtered = qp::apply_file_filter(results, "src/*/*.cpp");
    EXPECT_EQ(filtered.size(), 2u);
    EXPECT_EQ(filtered[0].value("path", ""), "src/cli/search.cpp");
    EXPECT_EQ(filtered[1].value("path", ""), "src/server/server.cpp");
}

TEST(QueryParserFilters, FileFilterEmptyGlobPassesThrough) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "x"));
    auto filtered = qp::apply_file_filter(results, "");
    EXPECT_EQ(filtered.size(), 1u);
}

TEST(QueryParserFilters, KindFilterDropsNonMatching) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "x", "function", "foo"));
    results.push_back(make_result("a.cpp", "x", "class", "Bar"));
    results.push_back(make_result("a.cpp", "x", "function", "baz"));

    auto filtered = qp::apply_kind_filter(results, {"function"});
    EXPECT_EQ(filtered.size(), 2u);
    EXPECT_EQ(filtered[0].at("context").value("block_name", ""), "foo");
    EXPECT_EQ(filtered[1].at("context").value("block_name", ""), "baz");
}

TEST(QueryParserFilters, KindFilterIsCaseInsensitive) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "x", "Function", "foo"));
    results.push_back(make_result("a.cpp", "x", "FUNCTION", "bar"));

    auto filtered = qp::apply_kind_filter(results, {"function"});
    EXPECT_EQ(filtered.size(), 2u);
}

TEST(QueryParserFilters, KindFilterMultipleKindsORed) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "x", "function", "foo"));
    results.push_back(make_result("a.cpp", "x", "class", "Bar"));
    results.push_back(make_result("a.cpp", "x", "method", "baz"));

    auto filtered = qp::apply_kind_filter(results, {"function", "class"});
    EXPECT_EQ(filtered.size(), 2u);
}

TEST(QueryParserFilters, SymbolFilterSubstringMatch) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "x", "function", "Request"));
    results.push_back(make_result("a.cpp", "x", "function", "RequestHandler"));
    results.push_back(make_result("a.cpp", "x", "function", "Response"));

    auto filtered = qp::apply_symbol_filter(results, {"Request"});
    EXPECT_EQ(filtered.size(), 2u);
}

TEST(QueryParserFilters, SymbolFilterCaseInsensitive) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "x", "function", "MyHandler"));
    results.push_back(make_result("a.cpp", "x", "function", "myhandler"));

    auto filtered = qp::apply_symbol_filter(results, {"HANDLER"});
    EXPECT_EQ(filtered.size(), 2u);
}

TEST(QueryParserFilters, ExclusionDropsMatchTermInLine) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "auth login", "", ""));
    results.push_back(make_result("a.cpp", "auth test_login", "", ""));

    auto filtered = qp::apply_exclusion_filter(results, {"test"});
    EXPECT_EQ(filtered.size(), 1u);
    EXPECT_EQ(filtered[0].value("match", ""), "auth login");
}

TEST(QueryParserFilters, ExclusionDropsMatchTermInPath) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("src/auth.cpp", "Request", "", ""));
    results.push_back(make_result("tests/auth_test.cpp", "Request", "", ""));

    auto filtered = qp::apply_exclusion_filter(results, {"test"});
    EXPECT_EQ(filtered.size(), 1u);
    EXPECT_EQ(filtered[0].value("path", ""), "src/auth.cpp");
}

TEST(QueryParserFilters, ExclusionMultipleTermsAnyDrops) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "Request", "", ""));
    results.push_back(make_result("a.cpp", "Request_legacy", "", ""));
    results.push_back(make_result("deprecated/a.cpp", "Request", "", ""));

    auto filtered = qp::apply_exclusion_filter(results,
                                               {"legacy", "deprecated"});
    EXPECT_EQ(filtered.size(), 1u);
    EXPECT_EQ(filtered[0].value("path", ""), "a.cpp");
    EXPECT_EQ(filtered[0].value("match", ""), "Request");
}

TEST(QueryParserFilters, ApplyAllComposesFilters) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("src/cli/search.cpp", "auth login",
                                  "function", "Request"));
    results.push_back(make_result("src/cli/search.hpp", "auth login",
                                  "function", "Request"));  // wrong ext
    results.push_back(make_result("src/cli/search.cpp", "test login",
                                  "function", "Request"));  // exclusion
    results.push_back(make_result("src/cli/search.cpp", "auth login",
                                  "class", "Request"));     // wrong kind
    results.push_back(make_result("src/cli/search.cpp", "auth login",
                                  "function", "Other"));    // wrong symbol

    auto p = qp::parse("file:*.cpp kind:function symbol:Request -test auth");
    auto filtered = qp::apply_all(results, p);
    EXPECT_EQ(filtered.size(), 1u);
    EXPECT_EQ(filtered[0].value("path", ""), "src/cli/search.cpp");
    EXPECT_EQ(filtered[0].value("match", ""), "auth login");
}

TEST(QueryParserFilters, ApplyAllPassThroughWithNoDirectives) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "x"));
    results.push_back(make_result("b.cpp", "y"));

    auto p = qp::parse("auth");
    auto filtered = qp::apply_all(results, p);
    EXPECT_EQ(filtered.size(), 2u);
}

// -- rank_options tests ------------------------------------------------------
//
// Pure ranking and context-filter logic. No server needed. Covers strategy
// parsing (relevance/recency/file-type + aliases), context filter parsing
// (function/class/top-level + aliases), the block_type matrix, and the JSON
// re-rank helpers. `apply_recency` is exercised against real temp files so
// the mtime sort path (the one with I/O) is verified end-to-end.

namespace ro = ::lci::cli::rank_options;

TEST(RankOptionsParseStrategy, EmptyDefaultsToRelevance) {
    EXPECT_EQ(ro::parse_strategy(""), ro::RankStrategy::Relevance);
}

TEST(RankOptionsParseStrategy, RelevanceRecognized) {
    EXPECT_EQ(ro::parse_strategy("relevance"), ro::RankStrategy::Relevance);
    EXPECT_EQ(ro::parse_strategy("RELEVANCE"), ro::RankStrategy::Relevance);
}

TEST(RankOptionsParseStrategy, RecencyRecognized) {
    EXPECT_EQ(ro::parse_strategy("recency"), ro::RankStrategy::Recency);
    EXPECT_EQ(ro::parse_strategy("Recency"), ro::RankStrategy::Recency);
}

TEST(RankOptionsParseStrategy, FileTypeRecognizedHyphenAndUnderscore) {
    EXPECT_EQ(ro::parse_strategy("file-type"), ro::RankStrategy::FileType);
    EXPECT_EQ(ro::parse_strategy("file_type"), ro::RankStrategy::FileType);
    EXPECT_EQ(ro::parse_strategy("FILE-TYPE"), ro::RankStrategy::FileType);
}

TEST(RankOptionsParseStrategy, UnknownStrategy) {
    // Unrecognized values fall through to Unknown.
    EXPECT_EQ(ro::parse_strategy("foo"), ro::RankStrategy::Unknown);
    EXPECT_EQ(ro::parse_strategy("bar-baz"), ro::RankStrategy::Unknown);
}

TEST(RankOptionsParseStrategy, ProximityAndSimilarityAreUnknown) {
    // lci has no such ranking; both used to pass as relevance.
    EXPECT_EQ(ro::parse_strategy("proximity"), ro::RankStrategy::Unknown);
    EXPECT_EQ(ro::parse_strategy("similarity"), ro::RankStrategy::Unknown);
}

TEST(RankOptionsParseContext, EmptyIsNone) {
    EXPECT_EQ(ro::parse_context_filter(""), ro::ContextFilter::None);
}

TEST(RankOptionsParseContext, FunctionAliases) {
    EXPECT_EQ(ro::parse_context_filter("function"), ro::ContextFilter::Function);
    EXPECT_EQ(ro::parse_context_filter("FUNCTION"), ro::ContextFilter::Function);
    EXPECT_EQ(ro::parse_context_filter("method"), ro::ContextFilter::Function);
    EXPECT_EQ(ro::parse_context_filter("func"), ro::ContextFilter::Function);
}

TEST(RankOptionsParseContext, ClassAliases) {
    EXPECT_EQ(ro::parse_context_filter("class"), ro::ContextFilter::Class);
    EXPECT_EQ(ro::parse_context_filter("struct"), ro::ContextFilter::Class);
    EXPECT_EQ(ro::parse_context_filter("interface"), ro::ContextFilter::Class);
    EXPECT_EQ(ro::parse_context_filter("trait"), ro::ContextFilter::Class);
    EXPECT_EQ(ro::parse_context_filter("impl"), ro::ContextFilter::Class);
    EXPECT_EQ(ro::parse_context_filter("record"), ro::ContextFilter::Class);
}

TEST(RankOptionsParseContext, TopLevelAliases) {
    EXPECT_EQ(ro::parse_context_filter("top-level"), ro::ContextFilter::TopLevel);
    EXPECT_EQ(ro::parse_context_filter("top_level"), ro::ContextFilter::TopLevel);
    EXPECT_EQ(ro::parse_context_filter("toplevel"), ro::ContextFilter::TopLevel);
    EXPECT_EQ(ro::parse_context_filter("top"), ro::ContextFilter::TopLevel);
    EXPECT_EQ(ro::parse_context_filter("global"), ro::ContextFilter::TopLevel);
}

TEST(RankOptionsParseContext, UnknownContext) {
    EXPECT_EQ(ro::parse_context_filter("module"), ro::ContextFilter::Unknown);
    EXPECT_EQ(ro::parse_context_filter("loop"), ro::ContextFilter::Unknown);
}

TEST(RankOptionsBlockTypeMatch, FunctionMatrix) {
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Function, "function"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Function, "method"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Function, "constructor"));
    EXPECT_FALSE(ro::block_type_matches(ro::ContextFilter::Function, "class"));
    EXPECT_FALSE(ro::block_type_matches(ro::ContextFilter::Function, ""));
    EXPECT_FALSE(ro::block_type_matches(ro::ContextFilter::Function, "lines"));
}

TEST(RankOptionsBlockTypeMatch, ClassMatrix) {
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Class, "class"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Class, "struct"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Class, "interface"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Class, "trait"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Class, "impl"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Class, "record"));
    EXPECT_FALSE(ro::block_type_matches(ro::ContextFilter::Class, "function"));
    EXPECT_FALSE(ro::block_type_matches(ro::ContextFilter::Class, ""));
}

TEST(RankOptionsBlockTypeMatch, TopLevelMatrix) {
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::TopLevel, ""));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::TopLevel, "lines"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::TopLevel, "context"));
    // A namespace/module container is still outside any function/class.
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::TopLevel, "namespace"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::TopLevel, "module"));
    EXPECT_FALSE(ro::block_type_matches(ro::ContextFilter::TopLevel, "function"));
    EXPECT_FALSE(ro::block_type_matches(ro::ContextFilter::TopLevel, "class"));
}

TEST(RankOptionsBlockTypeMatch, NoneAndUnknownPassThrough) {
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::None, "anything"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Unknown, "anything"));
}

TEST(RankOptionsBlockTypeMatch, CaseInsensitive) {
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Function, "FUNCTION"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::Class, "Struct"));
    EXPECT_TRUE(ro::block_type_matches(ro::ContextFilter::TopLevel, "Lines"));
}

TEST(RankOptionsContextFilter, FunctionDropsNonMatching) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "auth", "function", "login"));
    results.push_back(make_result("b.cpp", "auth", "class", "Login"));
    results.push_back(make_result("c.cpp", "auth", "method", "login"));
    results.push_back(make_result("d.cpp", "auth", "lines", ""));

    auto kept = ro::apply_context_filter(results, ro::ContextFilter::Function);
    EXPECT_EQ(kept.size(), 2u);
    EXPECT_EQ(kept[0].value("path", ""), "a.cpp");
    EXPECT_EQ(kept[1].value("path", ""), "c.cpp");
}

TEST(RankOptionsContextFilter, ClassDropsNonMatching) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "auth", "function", "login"));
    results.push_back(make_result("b.cpp", "auth", "class", "Login"));
    results.push_back(make_result("c.cpp", "auth", "struct", "Foo"));
    results.push_back(make_result("d.cpp", "auth", "interface", "I"));

    auto kept = ro::apply_context_filter(results, ro::ContextFilter::Class);
    EXPECT_EQ(kept.size(), 3u);
    EXPECT_EQ(kept[0].value("path", ""), "b.cpp");
    EXPECT_EQ(kept[1].value("path", ""), "c.cpp");
    EXPECT_EQ(kept[2].value("path", ""), "d.cpp");
}

TEST(RankOptionsContextFilter, TopLevelMatchesEmptyAndSentinel) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "auth", "function", "login"));
    results.push_back(make_result("b.cpp", "auth", "", ""));
    results.push_back(make_result("c.cpp", "auth", "lines", ""));
    results.push_back(make_result("d.cpp", "auth", "context", ""));

    auto kept = ro::apply_context_filter(results, ro::ContextFilter::TopLevel);
    EXPECT_EQ(kept.size(), 3u);
    EXPECT_EQ(kept[0].value("path", ""), "b.cpp");
    EXPECT_EQ(kept[1].value("path", ""), "c.cpp");
    EXPECT_EQ(kept[2].value("path", ""), "d.cpp");
}

TEST(RankOptionsContextFilter, NonePassesThrough) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "x"));
    results.push_back(make_result("b.cpp", "y"));

    auto kept = ro::apply_context_filter(results, ro::ContextFilter::None);
    EXPECT_EQ(kept.size(), 2u);
}

TEST(RankOptionsContextFilter, UnknownPassesThrough) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(make_result("a.cpp", "x", "function"));
    results.push_back(make_result("b.cpp", "y", "class"));

    auto kept = ro::apply_context_filter(results, ro::ContextFilter::Unknown);
    EXPECT_EQ(kept.size(), 2u);
}

TEST(RankOptionsContextFilter, EmptyResultsProducesEmpty) {
    nlohmann::json results = nlohmann::json::array();
    auto kept = ro::apply_context_filter(results, ro::ContextFilter::Function);
    EXPECT_EQ(kept.size(), 0u);
}

// -- Re-rank helpers ---------------------------------------------------------

namespace {
nlohmann::json scored_result(const std::string& path, double score) {
    nlohmann::json r;
    r["path"] = path;
    r["match"] = "x";
    r["line"] = 1;
    r["score"] = score;
    nlohmann::json ctx;
    ctx["block_type"] = "function";
    ctx["block_name"] = "f";
    r["context"] = ctx;
    return r;
}
}  // namespace

TEST(RankOptionsRelevance, SortsByScoreDescending) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(scored_result("a.cpp", 10.0));
    results.push_back(scored_result("b.cpp", 50.0));
    results.push_back(scored_result("c.cpp", 30.0));

    auto sorted = ro::apply_rank(results, ro::RankStrategy::Relevance);
    ASSERT_EQ(sorted.size(), 3u);
    EXPECT_EQ(sorted[0].value("path", ""), "b.cpp");  // 50
    EXPECT_EQ(sorted[1].value("path", ""), "c.cpp");  // 30
    EXPECT_EQ(sorted[2].value("path", ""), "a.cpp");  // 10
}

TEST(RankOptionsRelevance, StableOnTies) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(scored_result("a.cpp", 10.0));
    results.push_back(scored_result("b.cpp", 10.0));
    results.push_back(scored_result("c.cpp", 10.0));

    auto sorted = ro::apply_rank(results, ro::RankStrategy::Relevance);
    ASSERT_EQ(sorted.size(), 3u);
    EXPECT_EQ(sorted[0].value("path", ""), "a.cpp");
    EXPECT_EQ(sorted[1].value("path", ""), "b.cpp");
    EXPECT_EQ(sorted[2].value("path", ""), "c.cpp");
}

TEST(RankOptionsFileType, BoostsCodeOverDocsAndConfig) {
    nlohmann::json results = nlohmann::json::array();
    // Pure file-type re-rank: code (boost) > config (small boost) > unknown (0)
    // > docs (penalty). Engine score is irrelevant — file-type wins.
    results.push_back(scored_result("README.md", 9999.0));     // doc penalty
    results.push_back(scored_result("config.json", 1.0));      // config boost
    results.push_back(scored_result("src/main.cpp", 1.0));     // code boost

    auto sorted = ro::apply_rank(results, ro::RankStrategy::FileType);
    ASSERT_EQ(sorted.size(), 3u);
    EXPECT_EQ(sorted[0].value("path", ""), "src/main.cpp");
    EXPECT_EQ(sorted[1].value("path", ""), "config.json");
    EXPECT_EQ(sorted[2].value("path", ""), "README.md");
}

TEST(RankOptionsFileType, PreservesOriginalScore) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(scored_result("a.cpp", 42.5));

    auto sorted = ro::apply_rank(results, ro::RankStrategy::FileType);
    ASSERT_EQ(sorted.size(), 1u);
    EXPECT_TRUE(sorted[0].contains("original_score"));
    EXPECT_DOUBLE_EQ(sorted[0]["original_score"].get<double>(), 42.5);
    // New score is the file-type score for `.cpp` (kCodeFileBoost=50.0).
    EXPECT_DOUBLE_EQ(sorted[0]["score"].get<double>(), 50.0);
}

TEST(RankOptionsRecency, SortsByFileMtimeDescending) {
    // Create three temp files in deterministic mtime order so the sort
    // is verifiable. Use std::filesystem to set mtime explicitly so the
    // test is robust against fast-filesystem timestamp granularity.
    namespace fs = std::filesystem;
    auto tmpdir = fs::temp_directory_path() /
                  ("lci_rank_test_" + std::to_string(lci::portable::process_id()));
    fs::create_directories(tmpdir);

    auto write_file = [&](const std::string& name, std::string_view body) {
        auto p = tmpdir / name;
        std::ofstream(p.string()) << body;
        return p.string();
    };

    auto path_a = write_file("a.cpp", "old");
    auto path_b = write_file("b.cpp", "newest");
    auto path_c = write_file("c.cpp", "middle");

    auto now = fs::file_time_type::clock::now();
    fs::last_write_time(path_a, now - std::chrono::hours(48));
    fs::last_write_time(path_b, now);
    fs::last_write_time(path_c, now - std::chrono::hours(24));

    nlohmann::json results = nlohmann::json::array();
    results.push_back(scored_result(path_a, 100.0));  // engine says best
    results.push_back(scored_result(path_b, 1.0));    // newest
    results.push_back(scored_result(path_c, 50.0));   // middle

    auto sorted = ro::apply_rank(results, ro::RankStrategy::Recency);
    ASSERT_EQ(sorted.size(), 3u);
    EXPECT_EQ(sorted[0].value("path", ""), path_b);  // now
    EXPECT_EQ(sorted[1].value("path", ""), path_c);  // -24h
    EXPECT_EQ(sorted[2].value("path", ""), path_a);  // -48h
    // mtime_epoch is stamped on each row.
    EXPECT_GT(sorted[0].value("mtime_epoch", static_cast<int64_t>(0)),
              sorted[1].value("mtime_epoch", static_cast<int64_t>(0)));

    fs::remove_all(tmpdir);
}

TEST(RankOptionsRecency, MissingFilesSinkToBottom) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(scored_result("/tmp/lci_does_not_exist_42.cpp", 100.0));
    // Use the source file we know exists at runtime — the test binary's
    // cwd is the build dir, but absolute paths under /tmp don't resolve,
    // so use one we can reliably stat: argv[0] of the test process.
    // Simpler: create a temp file and reference it.
    namespace fs = std::filesystem;
    auto tmpfile = fs::temp_directory_path() /
                   ("lci_rank_real_" + std::to_string(lci::portable::process_id()) + ".cpp");
    std::ofstream(tmpfile.string()) << "real";

    results.push_back(scored_result(tmpfile.string(), 1.0));

    auto sorted = ro::apply_rank(results, ro::RankStrategy::Recency);
    ASSERT_EQ(sorted.size(), 2u);
    EXPECT_EQ(sorted[0].value("path", ""), tmpfile.string());  // real file first
    EXPECT_EQ(sorted[1].value("path", ""),
              "/tmp/lci_does_not_exist_42.cpp");                // mtime=0 last
    EXPECT_EQ(sorted[1].value("mtime_epoch", static_cast<int64_t>(-1)),
              static_cast<int64_t>(0));

    fs::remove(tmpfile);
}

TEST(RankOptionsApplyRank, UnknownStrategyPassesThrough) {
    nlohmann::json results = nlohmann::json::array();
    results.push_back(scored_result("a.cpp", 1.0));
    results.push_back(scored_result("b.cpp", 100.0));

    // Unknown strategies should not reshape or drop results.
    auto out = ro::apply_rank(results, ro::RankStrategy::Unknown);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].value("path", ""), "a.cpp");
    EXPECT_EQ(out[1].value("path", ""), "b.cpp");
}

TEST(RankOptionsApplyRank, EmptyResultsProducesEmpty) {
    nlohmann::json results = nlohmann::json::array();
    EXPECT_EQ(ro::apply_rank(results, ro::RankStrategy::Relevance).size(), 0u);
    EXPECT_EQ(ro::apply_rank(results, ro::RankStrategy::Recency).size(), 0u);
    EXPECT_EQ(ro::apply_rank(results, ro::RankStrategy::FileType).size(), 0u);
}

// -- ast_filters classifier tests --------------------------------------------
//
// Direct unit tests for the AST-aware match-position classifiers backing
// `--comments-only`, `--code-only`, and `--strings-only`. These exercise the
// pure heuristic without going through the server. Columns are 0-based byte
// offsets (the one column contract, include/lci/cli/column.h); -1 means
// "position not recorded".

namespace af = ::lci::cli::ast_filters;

TEST(AstFiltersString, MatchInsideDoubleQuoted) {
    // `int x = "foo bar";` — column 11 ('o' in foo) is inside the literal.
    std::string line = "int x = \"foo bar\";";
    EXPECT_TRUE(af::match_is_in_string_literal(line, 11));
}

TEST(AstFiltersString, MatchOutsideDoubleQuoted) {
    // Column 0 ('i' of int) is in code, not a string.
    std::string line = "int x = \"foo\";";
    EXPECT_FALSE(af::match_is_in_string_literal(line, 0));
}

TEST(AstFiltersString, MatchInsideSingleQuoted) {
    // `char c = 'X';` — column 10 (the 'X') is inside the literal.
    std::string line = "char c = 'X';";
    EXPECT_TRUE(af::match_is_in_string_literal(line, 10));
}

TEST(AstFiltersString, EscapedQuoteDoesNotCloseLiteral) {
    // `"a\"b"` — backslash-escaped quote keeps us in-string for 'b'.
    std::string line = "x = \"a\\\"b\";";
    // 0-based: x=0 space=1 ==2 space=3 "=4 a=5 \=6 "=7 b=8 "=9 ;=10
    // So 'b' is at column 8.
    EXPECT_TRUE(af::match_is_in_string_literal(line, 8));
}

TEST(AstFiltersString, MatchInComment) {
    // `// hello world` — column 4 ('h' of hello) is in a comment, NOT a string.
    std::string line = "// hello world";
    EXPECT_FALSE(af::match_is_in_string_literal(line, 4));
}

TEST(AstFiltersString, QuoteInsideCommentDoesNotOpenString) {
    // `// "hello"` — the quotes are inside a comment, no string is opened.
    // The 'h' is at column 4 (still inside the comment).
    std::string line = "// \"hello\"";
    EXPECT_FALSE(af::match_is_in_string_literal(line, 4));
}

TEST(AstFiltersString, ColumnZeroIsARealPosition) {
    // 0-based contract: column 0 is the first byte of the line, a REAL
    // position — here 'x', which is code, not a string.
    std::string line = "x = \"foo\";";
    EXPECT_FALSE(af::match_is_in_string_literal(line, 0));
}

TEST(AstFiltersString, NegativeColumnReturnsFalse) {
    // kColumnUnknown (-1): position not recorded — report false, caller
    // falls back to line-level heuristics.
    EXPECT_FALSE(af::match_is_in_string_literal("anything", -1));
}

TEST(AstFiltersString, ColumnPastEndReturnsFalse) {
    std::string line = "abc";
    EXPECT_FALSE(af::match_is_in_string_literal(line, 100));
}

TEST(AstFiltersString, TripleDoubleQuoteInside) {
    // Python triple-quoted string: `x = """body"""`. Column 8 ('o' of body)
    // is inside the literal.
    std::string line = "x = \"\"\"body\"\"\"";
    // x(0) space(1) =(2) space(3) "(4) "(5) "(6) b(7) o(8) d(9) y(10) ...
    EXPECT_TRUE(af::match_is_in_string_literal(line, 8));
}

TEST(AstFiltersString, UnclosedLiteralRunsThroughEol) {
    // Unclosed `"...` — match anywhere after the opener should report
    // in-string (we treat the literal as continuing through EOL).
    std::string line = "x = \"unterminated";
    // 'u' of "unterminated" sits right after the opening quote at column 4.
    EXPECT_TRUE(af::match_is_in_string_literal(line, 5));
}

TEST(AstFiltersString, BlockCommentSameLineNotString) {
    // `/* hello */` — `hello` is in a comment, not a string.
    std::string line = "x = /* hello */ 42;";
    // 'h' position: x(0) space(1) =(2) space(3) /(4) *(5) space(6) h(7)
    EXPECT_FALSE(af::match_is_in_string_literal(line, 7));
}

TEST(AstFiltersComment, LineLeadingSlashSlash) {
    // `// comment` — every column is in a comment, including leading ws.
    EXPECT_TRUE(af::match_is_in_comment("// hello", 0, LangId::Cpp));
    EXPECT_TRUE(af::match_is_in_comment("// hello", 4, LangId::Cpp));
    EXPECT_TRUE(af::match_is_in_comment("    // indented", 3, LangId::Cpp));
    EXPECT_TRUE(af::match_is_in_comment("    // indented", 8, LangId::Cpp));
}

TEST(AstFiltersComment, LineLeadingHash) {
    EXPECT_TRUE(af::match_is_in_comment("# python comment", 0, LangId::Python));
    EXPECT_TRUE(af::match_is_in_comment("# python comment", 9, LangId::Python));
}

TEST(AstFiltersComment, HashIsLanguageGatedNotUngated) {
    // The deleted `rest.front() == '#'` copy classified EVERY leading-#
    // line as a comment. The shared predicate gates it: a C/C++
    // preprocessor line is CODE at any column, while a Python `#` line is a
    // comment at any column.
    EXPECT_FALSE(af::match_is_in_comment("#include <vector>", 0, LangId::Cpp));
    EXPECT_FALSE(af::match_is_in_comment("#include <vector>", 10,
                                         LangId::Cpp));
    EXPECT_FALSE(af::match_is_in_comment("#pragma once", 0, LangId::Cpp));
    EXPECT_FALSE(af::match_is_in_comment("#endif", 0, LangId::C));
    EXPECT_TRUE(af::match_is_in_comment("# note", 0, LangId::Python));
    EXPECT_TRUE(af::match_is_in_comment("# note", 5, LangId::Python));
}

TEST(AstFiltersComment, InlineHashGatedOnCodeLine) {
    // Trailing `# comment` on a code line: comment from the `#` opener for
    // Python, but a mid-line `#` in C/C++ is not a comment opener.
    EXPECT_TRUE(af::match_is_in_comment("code()  # tail", 9, LangId::Python));
    EXPECT_FALSE(af::match_is_in_comment("code()  # tail", 4, LangId::Python));
    EXPECT_FALSE(af::match_is_in_comment("a # b", 3, LangId::Cpp));
}

TEST(AstFiltersComment, InlineSlashSlashSplitsLine) {
    // `int x = 1; // tail` — column on the code part is NOT a comment, but
    // a column at or past the `//` opener IS.
    std::string line = "int x = 1; // tail";
    // i(0) n(1) t(2) space(3) x(4) space(5) =(6) space(7) 1(8) ;(9)
    // space(10) /(11) /(12) space(13) t(14)
    EXPECT_FALSE(af::match_is_in_comment(line, 4, LangId::Cpp));  // 'x' in code
    EXPECT_TRUE(af::match_is_in_comment(line, 11, LangId::Cpp));  // first '/' of `//`
    EXPECT_TRUE(af::match_is_in_comment(line, 14, LangId::Cpp));  // 't' of tail
}

TEST(AstFiltersComment, SlashSlashInsideStringNotComment) {
    // `s = "https://example.com";` — the `//` is inside a string and must
    // NOT mark the rest of the line as comment. Match on `e` of `example`
    // is in a string, not a comment.
    std::string line = "s = \"https://example.com\";";
    // s(0) space(1) =(2) space(3) "(4) h(5) t(6) t(7) p(8) s(9)
    // :(10) /(11) /(12) e(13)
    EXPECT_FALSE(af::match_is_in_comment(line, 13, LangId::Cpp));
}

TEST(AstFiltersComment, BlockCommentCloserOnLine) {
    // `body */ rest` — columns up to and including the `/` of `*/` are
    // comment, columns after are code.
    std::string line = "body */ rest";
    // b(0) o(1) d(2) y(3) space(4) *(5) /(6) space(7) r(8) e(9) s(10) t(11)
    EXPECT_TRUE(af::match_is_in_comment(line, 0, LangId::Cpp));   // 'b' inside comment tail
    EXPECT_TRUE(af::match_is_in_comment(line, 6, LangId::Cpp));   // closing '/'
    EXPECT_FALSE(af::match_is_in_comment(line, 8, LangId::Cpp));  // 'r' of rest -> code
}

TEST(AstFiltersComment, BlockCommentOpenerWithoutCloser) {
    // `code /* tail` — every column from the `/*` opener is comment.
    std::string line = "x = 1 /* tail";
    // x(0) space(1) =(2) space(3) 1(4) space(5) /(6) *(7) space(8) t(9)
    EXPECT_FALSE(af::match_is_in_comment(line, 0, LangId::Cpp));
    EXPECT_TRUE(af::match_is_in_comment(line, 6, LangId::Cpp));
    EXPECT_TRUE(af::match_is_in_comment(line, 9, LangId::Cpp));
}

TEST(AstFiltersComment, BlockCommentSameLineWithCode) {
    // `int x = /* note */ 42;` — `note` columns are comment, `42` is code.
    std::string line = "int x = /* note */ 42;";
    // ...space(7) /(8) *(9) space(10) n(11) o(12) t(13) e(14) space(15)
    // *(16) /(17) space(18) 4(19)
    EXPECT_TRUE(af::match_is_in_comment(line, 11, LangId::Cpp));   // 'n' of note
    EXPECT_FALSE(af::match_is_in_comment(line, 19, LangId::Cpp));  // '4' of 42
}

TEST(AstFiltersComment, UnknownColumnFallsBackToLineHeuristic) {
    // kColumnUnknown (-1) -> line-level classification: a leading `//` line
    // reports comment, a code line reports not-comment.
    EXPECT_TRUE(af::match_is_in_comment("// only", -1, LangId::Cpp));
    EXPECT_FALSE(af::match_is_in_comment("int x = 1;", -1, LangId::Cpp));
    // Language still gates the fallback: `#include` with no column is code.
    EXPECT_FALSE(af::match_is_in_comment("#include <vector>", -1, LangId::Cpp));
    EXPECT_TRUE(af::match_is_in_comment("# note", -1, LangId::Python));
}

TEST(AstFiltersComment, EmptyOrWhitespaceLine) {
    EXPECT_FALSE(af::match_is_in_comment("", 0, LangId::Cpp));
    EXPECT_FALSE(af::match_is_in_comment("   ", 0, LangId::Cpp));
}

// -- ast_filters JSON transform tests ----------------------------------------

TEST(AstFiltersApplyCommentsOnly, KeepsOnlyCommentRows) {
    nlohmann::json comment_row;
    comment_row["path"] = "/no/such/file.cpp";
    comment_row["line"] = 1;
    comment_row["column"] = 0;
    comment_row["context"] = {{"start_line", 1}, {"lines", {"// in a comment"}}};

    nlohmann::json code_row;
    code_row["path"] = "/no/such/file.cpp";
    code_row["line"] = 2;
    code_row["column"] = 0;
    code_row["context"] = {{"start_line", 2}, {"lines", {"int x = 1;"}}};

    nlohmann::json string_row;
    string_row["path"] = "/no/such/file.cpp";
    string_row["line"] = 3;
    string_row["column"] = 10;  // closing quote of the string literal
    string_row["context"] = {{"start_line", 3}, {"lines", {"x = \"hello\";"}}};

    nlohmann::json results =
        nlohmann::json::array({comment_row, code_row, string_row});
    auto kept = af::apply_comments_only(results);
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_EQ(kept[0]["line"].get<int>(), 1);
}

TEST(AstFiltersApplyStringsOnly, KeepsOnlyStringRows) {
    nlohmann::json comment_row;
    comment_row["path"] = "/no/such/file.cpp";
    comment_row["line"] = 1;
    comment_row["column"] = 4;
    comment_row["context"] = {{"start_line", 1}, {"lines", {"// hello"}}};

    nlohmann::json code_row;
    code_row["path"] = "/no/such/file.cpp";
    code_row["line"] = 2;
    code_row["column"] = 0;
    code_row["context"] = {{"start_line", 2}, {"lines", {"int x = 1;"}}};

    // `x = "hello";` — 'h' at column 5.
    nlohmann::json string_row;
    string_row["path"] = "/no/such/file.cpp";
    string_row["line"] = 3;
    string_row["column"] = 5;
    string_row["context"] = {{"start_line", 3}, {"lines", {"x = \"hello\";"}}};

    nlohmann::json results =
        nlohmann::json::array({comment_row, code_row, string_row});
    auto kept = af::apply_strings_only(results);
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_EQ(kept[0]["line"].get<int>(), 3);
}

TEST(AstFiltersApplyCodeOnly, DropsCommentAndStringRows) {
    nlohmann::json comment_row;
    comment_row["path"] = "/no/such/file.cpp";
    comment_row["line"] = 1;
    comment_row["column"] = 4;
    comment_row["context"] = {{"start_line", 1}, {"lines", {"// hello"}}};

    nlohmann::json code_row;
    code_row["path"] = "/no/such/file.cpp";
    code_row["line"] = 2;
    code_row["column"] = 4;  // 'x' in `int x = 1;`
    code_row["context"] = {{"start_line", 2}, {"lines", {"int x = 1;"}}};

    nlohmann::json string_row;
    string_row["path"] = "/no/such/file.cpp";
    string_row["line"] = 3;
    string_row["column"] = 5;  // 'h' inside `x = "hello";`
    string_row["context"] = {{"start_line", 3}, {"lines", {"x = \"hello\";"}}};

    nlohmann::json results =
        nlohmann::json::array({comment_row, code_row, string_row});
    auto kept = af::apply_code_only(results);
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_EQ(kept[0]["line"].get<int>(), 2);
}

TEST(AstFiltersApply, KeepsCppIncludeDropsPyHash) {
    // The AST `--code-only` / `--comments-only` path must classify a
    // leading `#` by LANGUAGE, not unconditionally. `match_is_in_comment`
    // used to carry a third, language-UNGATED copy of the `rest.front() ==
    // '#'` rule, so `apply_code_only` silently deleted every C/C++
    // preprocessor row (2,345 such lines under src/ + include/ in this
    // repo). Now it delegates whole-line classification to the shared
    // predicate lci::line_is_comment_only with the row's language resolved
    // from its path.
    nlohmann::json cpp_inc;
    cpp_inc["path"] = "/no/such/x.cpp";
    cpp_inc["line"] = 1;
    cpp_inc["column"] = 10;  // byte offset of `v` in `vector`
    cpp_inc["context"] = {{"start_line", 1}, {"lines", {"#include <vector>"}}};
    auto kept_cpp = af::apply_code_only(nlohmann::json::array({cpp_inc}));
    EXPECT_EQ(kept_cpp.size(), 1u)
        << "C/C++ #include must SURVIVE --code-only (it is code)";
    auto comment_cpp = af::apply_comments_only(nlohmann::json::array({cpp_inc}));
    EXPECT_EQ(comment_cpp.size(), 0u)
        << "C/C++ #include must NOT be reported by --comments-only";

    nlohmann::json py_note;
    py_note["path"] = "/no/such/x.py";
    py_note["line"] = 1;
    py_note["column"] = 2;  // byte offset of `n` in `note`
    py_note["context"] = {{"start_line", 1}, {"lines", {"# note"}}};
    auto kept_py = af::apply_code_only(nlohmann::json::array({py_note}));
    EXPECT_EQ(kept_py.size(), 0u)
        << "Python '# note' must be DROPPED by --code-only (it is a comment)";
    auto comment_py = af::apply_comments_only(nlohmann::json::array({py_note}));
    EXPECT_EQ(comment_py.size(), 1u)
        << "Python '# note' must be kept by --comments-only";
}

TEST(AstFiltersApply, EmptyInputProducesEmpty) {
    EXPECT_EQ(af::apply_comments_only(nlohmann::json::array()).size(), 0u);
    EXPECT_EQ(af::apply_strings_only(nlohmann::json::array()).size(), 0u);
    EXPECT_EQ(af::apply_code_only(nlohmann::json::array()).size(), 0u);
}

TEST(AstFiltersApply, MissingMetadataPassesThrough) {
    // Rows without path or line should be passed through (graceful
    // degradation — never silently drop on malformed input).
    nlohmann::json results = nlohmann::json::array();
    results.push_back({{"score", 1.0}});  // no path/line
    auto out = af::apply_comments_only(results);
    EXPECT_EQ(out.size(), 1u);
    out = af::apply_strings_only(results);
    EXPECT_EQ(out.size(), 1u);
    out = af::apply_code_only(results);
    EXPECT_EQ(out.size(), 1u);
}

TEST(AstFiltersApply, PreservesInputOrdering) {
    // Stable order: rows that survive the filter should appear in the
    // same relative order as the input. Each row's embedded context
    // `start_line` aligns with the row's `line` so `read_match_line`
    // resolves the matched line text from the context block (no disk
    // read).
    auto make_row = [](int line_no) {
        nlohmann::json r;
        r["path"] = "/no/such/file.cpp";
        r["line"] = line_no;
        r["column"] = 0;
        r["context"] = {{"start_line", line_no}, {"lines", {"// kept"}}};
        return r;
    };
    nlohmann::json results =
        nlohmann::json::array({make_row(10), make_row(20), make_row(30)});
    auto kept = af::apply_comments_only(results);
    ASSERT_EQ(kept.size(), 3u);
    EXPECT_EQ(kept[0]["line"].get<int>(), 10);
    EXPECT_EQ(kept[1]["line"].get<int>(), 20);
    EXPECT_EQ(kept[2]["line"].get<int>(), 30);
}

// -- split_literal_alternation (bare `a|b` OR queries) ------------------------
//
// Reviewers typed `lci search "FileWatcher|DebouncedRebuilder"` (no --regex)
// and got a silent zero: the literal engine searched for the pipe byte
// verbatim. A top-level alternation of PURE literals is unambiguous — treat
// it as a multi-pattern OR through the existing literal fast path. Anything
// carrying real regex syntax stays out (that is --regex territory).

TEST(SplitLiteralAlternation, TwoNames) {
    auto terms =
        grep_filters::split_literal_alternation("FileWatcher|DebouncedRebuilder");
    ASSERT_EQ(terms.size(), 2u);
    EXPECT_EQ(terms[0], "FileWatcher");
    EXPECT_EQ(terms[1], "DebouncedRebuilder");
}

TEST(SplitLiteralAlternation, ThreeNamesWithSpaces) {
    auto terms = grep_filters::split_literal_alternation("foo bar|baz|qux");
    ASSERT_EQ(terms.size(), 3u);
    EXPECT_EQ(terms[0], "foo bar");
}

TEST(SplitLiteralAlternation, SingleTermIsNotAlternation) {
    EXPECT_TRUE(grep_filters::split_literal_alternation("FileWatcher").empty());
}

TEST(SplitLiteralAlternation, EmptyBranchDisqualifies) {
    EXPECT_TRUE(grep_filters::split_literal_alternation("foo|").empty());
    EXPECT_TRUE(grep_filters::split_literal_alternation("|foo").empty());
    EXPECT_TRUE(grep_filters::split_literal_alternation("a||b").empty());
}

TEST(SplitLiteralAlternation, RegexMetaInBranchDisqualifies) {
    // These need --regex; silently splitting them would change semantics.
    EXPECT_TRUE(grep_filters::split_literal_alternation("\\d+|foo").empty());
    EXPECT_TRUE(grep_filters::split_literal_alternation("foo.*|bar").empty());
    EXPECT_TRUE(grep_filters::split_literal_alternation("(foo)|bar").empty());
    EXPECT_TRUE(grep_filters::split_literal_alternation("foo[ab]|bar").empty());
    EXPECT_TRUE(grep_filters::split_literal_alternation("^foo|bar").empty());
    EXPECT_TRUE(grep_filters::split_literal_alternation("foo|bar$").empty());
}

TEST(SplitLiteralAlternation, PunctuationLiteralsStayLiteral) {
    // '.'/'('/etc. are regex meta — a branch carrying them is ambiguous, so
    // the split declines and the pattern flows through the plain literal path
    // (which already handles punctuation bytes).
    EXPECT_TRUE(grep_filters::split_literal_alternation(".dump(|catch").empty());
}

// -- group_rows_by_file (per-file grouped output, --group) --------------------
//
// Reviewer need: "which files mention any of these N names, grouped per file
// with counts". Groups server result rows by path (first-appearance order),
// with total count, sorted deduped line list, and per-term counts.

namespace {

nlohmann::json make_group_row(const std::string& path, int line,
                              const std::string& match) {
    return nlohmann::json{{"path", path}, {"line", line}, {"match", match}};
}

}  // namespace

TEST(GroupRowsByFile, GroupsAndCountsPerTerm) {
    nlohmann::json rows = nlohmann::json::array();
    rows.push_back(make_group_row("src/a.cpp", 3, "FileWatcher"));
    rows.push_back(make_group_row("src/b.cpp", 1, "DebouncedRebuilder"));
    rows.push_back(make_group_row("src/a.cpp", 9, "FileWatcher"));

    auto groups = grep_filters::group_rows_by_file(
        rows, {"FileWatcher", "DebouncedRebuilder"}, false);
    ASSERT_EQ(groups.size(), 2u);
    EXPECT_EQ(groups[0]["path"], "src/a.cpp");
    EXPECT_EQ(groups[0]["count"].get<int>(), 2);
    ASSERT_EQ(groups[0]["lines"].size(), 2u);
    EXPECT_EQ(groups[0]["lines"][0].get<int>(), 3);
    EXPECT_EQ(groups[0]["lines"][1].get<int>(), 9);
    EXPECT_EQ(groups[0]["terms"]["FileWatcher"].get<int>(), 2);
    EXPECT_FALSE(groups[0]["terms"].contains("DebouncedRebuilder"));
    EXPECT_EQ(groups[1]["path"], "src/b.cpp");
    EXPECT_EQ(groups[1]["terms"]["DebouncedRebuilder"].get<int>(), 1);
}

TEST(GroupRowsByFile, CaseInsensitiveTermAttribution) {
    nlohmann::json rows = nlohmann::json::array();
    rows.push_back(make_group_row("a.go", 5, "filewatcher"));
    auto groups =
        grep_filters::group_rows_by_file(rows, {"FileWatcher"}, true);
    ASSERT_EQ(groups.size(), 1u);
    // Attribution folds case; the reported key is the QUERY term so callers
    // can join counts back to what they asked for.
    EXPECT_EQ(groups[0]["terms"]["FileWatcher"].get<int>(), 1);
}

TEST(GroupRowsByFile, DuplicateLinesDedupedInLineList) {
    nlohmann::json rows = nlohmann::json::array();
    rows.push_back(make_group_row("a.go", 7, "x"));
    rows.push_back(make_group_row("a.go", 7, "x"));
    auto groups = grep_filters::group_rows_by_file(rows, {"x"}, false);
    ASSERT_EQ(groups.size(), 1u);
    EXPECT_EQ(groups[0]["count"].get<int>(), 2);
    ASSERT_EQ(groups[0]["lines"].size(), 1u);
}

TEST(GroupRowsByFile, EmptyInput) {
    auto groups = grep_filters::group_rows_by_file(nlohmann::json::array(),
                                                   {"x"}, false);
    EXPECT_TRUE(groups.empty());
}

// -- S12 RED pins --------------------------------------------------------------
//
// Each test below pins a defect called out in task S12 and FAILS on the
// pre-fix tree. They are grouped by the GREEN commit that fixes them.

// -- no cwd auto-index: running a server-backed command from a directory with
// no .lci.kdl and no git root must fail naming `lci config init` instead of
// spawning a server that silently indexes the whole cwd.

TEST(CliConfigGuardTest, CwdWithoutConfigOrGitRootFailsNamingConfigInit) {
    namespace fs = std::filesystem;
    auto dir = lci::test::unique_temp_dir("lci_cli_no_config_");
    fs::create_directories(dir);
    // Neither .lci.kdl nor .git here, and the system temp dir is not inside
    // a git checkout.

    const fs::path old_cwd = fs::current_path();
    fs::current_path(dir);
    GlobalFlags flags;  // no --root, no -c: the cwd auto-pick path
    Config cfg;
    std::string err = load_config_with_overrides(flags, cfg);
    fs::current_path(old_cwd);

    EXPECT_FALSE(err.empty()) << "cwd without .lci.kdl/git root must not "
                                 "auto-index; got a valid config";
    EXPECT_NE(err.find("lci config init"), std::string::npos) << err;

    std::error_code ec;
    fs::remove_all(dir, ec);
}

// -- server spawn argv carries the global flags -------------------------------
//
// The auto-spawned server used to receive only --root: -c/--config,
// --include and --exclude were dropped, so every server-backed command
// silently ran against an index built with DIFFERENT filters than the
// invocation asked for.

namespace {

/// Offset of `flag`'s VALUE in argv, or npos when the flag is absent.
size_t flag_value_pos(const std::vector<std::string>& argv,
                      const std::string& flag) {
    for (size_t i = 0; i + 1 < argv.size(); ++i) {
        if (argv[i] == flag) return i + 1;
    }
    return std::string::npos;
}

}  // namespace

TEST(CliServerSpawnTest, SpawnArgvCarriesConfigIncludeExcludeFlags) {
    GlobalFlags flags;
    flags.config_path = "custom.kdl";
    flags.include = {"src/**"};
    flags.exclude = {"x/**"};
    Config cfg;
    cfg.project.root = "/repo";

    const auto argv = build_server_spawn_argv("/bin/lci", cfg, flags);

    ASSERT_EQ(argv.front(), "/bin/lci");
    EXPECT_EQ(argv.back(), "server");

    const size_t root_pos = flag_value_pos(argv, "--root");
    ASSERT_NE(root_pos, std::string::npos);
    EXPECT_EQ(argv[root_pos], "/repo");

    // -c is made absolute (against the cwd) so the spawned server reads the
    // file the user named regardless of its own working directory.
    const size_t config_pos = flag_value_pos(argv, "-c");
    ASSERT_NE(config_pos, std::string::npos) << "-c was dropped";
    EXPECT_TRUE(std::filesystem::path(argv[config_pos]).is_absolute())
        << argv[config_pos];
    EXPECT_EQ(std::filesystem::path(argv[config_pos]).filename(),
              "custom.kdl");

    const size_t inc_pos = flag_value_pos(argv, "--include");
    ASSERT_NE(inc_pos, std::string::npos) << "--include was dropped";
    EXPECT_EQ(argv[inc_pos], "src/**");

    const size_t exc_pos = flag_value_pos(argv, "--exclude");
    ASSERT_NE(exc_pos, std::string::npos) << "--exclude was dropped";
    EXPECT_EQ(argv[exc_pos], "x/**");
}

TEST(CliServerSpawnTest, SpawnArgvWithoutFlagsCarriesOnlyRoot) {
    GlobalFlags flags;
    Config cfg;
    cfg.project.root = "/repo";
    const auto argv = build_server_spawn_argv("/bin/lci", cfg, flags);
    EXPECT_EQ(flag_value_pos(argv, "-c"), std::string::npos);
    EXPECT_EQ(flag_value_pos(argv, "--include"), std::string::npos);
    EXPECT_EQ(flag_value_pos(argv, "--exclude"), std::string::npos);
}

// -- stale-server socket unlink is inode-guarded ------------------------------
//
// After a stale-build server is told to exit, a successor can bind the same
// socket path inside the 250ms exit-poll window. Unlinking unconditionally
// removed the SUCCESSOR's socket (alive, unreachable, holding the start
// lock). The unlink must fire only when the path's inode still matches the
// one observed before the kill.

#ifndef _WIN32
TEST(CliServerSpawnTest, SocketUnlinkOnlyWhenInodeMatches) {
    namespace fs = std::filesystem;
    auto dir = lci::test::unique_temp_dir("lci_cli_sock_inode_");
    fs::create_directories(dir);
    const fs::path sock = dir / "srv.sock";

    // Same inode observed before the kill -> unlinked.
    {
        std::ofstream f(sock);
        f << "x";
    }
    const auto id = socket_file_identity(sock.string());
    ASSERT_TRUE(id.valid);
    // Prepare the "successor" bind BEFORE unlinking the stale one (a fresh
    // create after unlink can recycle the just-freed inode, which is exactly
    // the aliasing the guard exists to distrust): distinct live files are
    // guaranteed distinct inodes.
    const fs::path successor = dir / "srv.sock.successor";
    {
        std::ofstream f(successor);
        f << "y";
    }
    EXPECT_TRUE(unlink_socket_if_identity(sock.string(), id));
    EXPECT_FALSE(fs::exists(sock));

    // Rebound path (the successor's inode) + pre-kill identity -> kept.
    fs::rename(successor, sock);
    const auto rebound = socket_file_identity(sock.string());
    ASSERT_TRUE(rebound.valid);
    ASSERT_NE(rebound.ino, id.ino);
    EXPECT_FALSE(unlink_socket_if_identity(sock.string(), id));
    EXPECT_TRUE(fs::exists(sock)) << "successor's socket was unlinked";
    // And the matching identity DOES unlink it.
    EXPECT_TRUE(unlink_socket_if_identity(sock.string(), rebound));

    std::error_code ec;
    fs::remove_all(dir, ec);
}
#endif  // _WIN32

// -- relative -c resolves against the cwd, not --root -------------------------
//
// `lci -r /repo -c mine.kdl` names ./mine.kdl — the directory the command was
// typed in. Resolving it against --root reads a different file (or, when the
// root happens to hold a same-named file, silently applies the wrong config).

TEST(CliConfigGuardTest, RelativeConfigResolvesAgainstCwdNotRoot) {
    namespace fs = std::filesystem;
    auto cwd_dir = lci::test::unique_temp_dir("lci_cli_relc_cwd_");
    auto root_dir = lci::test::unique_temp_dir("lci_cli_relc_root_");
    fs::create_directories(cwd_dir);
    fs::create_directories(root_dir);

    {
        std::ofstream f(cwd_dir / "custom.kdl");
        f << "search {\n  default_context_lines 66\n}\n";
    }
    {
        // Same-named file under --root with a DIFFERENT value: reading it
        // instead of the cwd file is the silent wrong-config defect.
        std::ofstream f(root_dir / "custom.kdl");
        f << "search {\n  default_context_lines 99\n}\n";
    }

    const fs::path old_cwd = fs::current_path();
    fs::current_path(cwd_dir);
    GlobalFlags flags;
    flags.root = root_dir.string();
    flags.config_path = "custom.kdl";
    Config cfg;
    std::string err = load_config_with_overrides(flags, cfg);
    fs::current_path(old_cwd);

    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(cfg.search.default_context_lines, 66)
        << "relative -c must resolve against the cwd, not --root";

    std::error_code ec;
    fs::remove_all(cwd_dir, ec);
    fs::remove_all(root_dir, ec);
}

// -- arrow patterns: `lci search '->next'` — a token starting with `->` is a
// C++ member-access pattern, not a `-` exclusion directive.

TEST(QueryParserArrow, ArrowTokenIsContentNotExclusion) {
    auto q = query_parser::parse("->next");
    EXPECT_TRUE(q.exclusions.empty());
    EXPECT_EQ(q.content_query, "->next");
}

TEST(QueryParserArrow, ArrowAfterTermStaysWhole) {
    // `x ->next`: the `->next` token must not be eaten as an exclusion of
    // `>next` — the pair is one logical query.
    auto q = query_parser::parse("x ->next");
    EXPECT_TRUE(q.exclusions.empty());
    EXPECT_EQ(q.content_query, "x ->next");
}

TEST(QueryParserArrow, PlainExclusionStillWorks) {
    auto q = query_parser::parse("auth -test");
    ASSERT_EQ(q.exclusions.size(), 1u);
    EXPECT_EQ(q.exclusions[0], "test");
    EXPECT_EQ(q.content_query, "auth");
}

// -- one column base: every CLI-facing `column` is a 0-based byte offset into
// the matched line (the base the server/search engine and the pinned goldens
// already use); -1 means "not recorded".

TEST(ColumnContract, RegexFilterResultsEmitsZeroBasedColumn) {
    // Line "ab foo": `foo` starts at byte offset 3. The -E row filter used
    // to emit 4 (1-based) while literal rows from the server carry 3
    // (0-based) — the two modes disagreed in --json output.
    nlohmann::json row;
    row["path"] = "/no/such/file";
    row["line"] = 1;
    row["column"] = 0;
    row["context"] = {{"start_line", 1}, {"lines", {"ab foo"}}};
    nlohmann::json results = nlohmann::json::array({row});

    RE2 re("foo");
    auto out = grep_filters::regex_filter_results(std::move(results), re);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0]["column"].get<int>(), 3);
    EXPECT_EQ(out[0]["match"].get<std::string>(), "foo");
}

TEST(ColumnContract, WordBoundaryAfterRegexRowIsNotOffByOne) {
    // `lci search -E foo -w`: the regex filter rewrote the column to 1-based
    // and apply_word_boundary then checked the byte window one position too
    // far right, so `foo` in "ab foo" (a real word hit) was DROPPED.
    nlohmann::json row;
    row["path"] = "/no/such/file";
    row["line"] = 1;
    row["column"] = 0;
    row["context"] = {{"start_line", 1}, {"lines", {"ab foo"}}};
    nlohmann::json results = nlohmann::json::array({row});

    RE2 re("foo");
    auto filtered = grep_filters::regex_filter_results(std::move(results), re);
    auto kept =
        grep_filters::apply_word_boundary(std::move(filtered), {"foo"}, false);
    EXPECT_EQ(kept.size(), 1u) << "word hit at a real boundary was dropped";

    // Discrimination: "abfood" has `foo` but not at a word boundary.
    nlohmann::json row2;
    row2["path"] = "/no/such/file";
    row2["line"] = 1;
    row2["column"] = 0;
    row2["context"] = {{"start_line", 1}, {"lines", {"abfood"}}};
    RE2 re2("foo");
    auto filtered2 = grep_filters::regex_filter_results(
        nlohmann::json::array({row2}), re2);
    auto kept2 = grep_filters::apply_word_boundary(std::move(filtered2),
                                                   {"foo"}, false);
    EXPECT_TRUE(kept2.empty());
}

// The engine records the first match of a line only.
TEST(ColumnContract, WordBoundaryLooksAtEveryMatchOfTheLine) {
    auto kept = [](const std::string& line, bool case_insensitive) {
        nlohmann::json row;
        row["path"] = "/no/such/file";
        row["line"] = 1;
        row["column"] = 0;
        row["match"] = "foo";
        row["context"] = {{"start_line", 1}, {"lines", {line}}};
        return grep_filters::apply_word_boundary(
            nlohmann::json::array({row}), {"foo"}, case_insensitive);
    };
    auto rows = kept("foobar = foo;", false);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0]["column"].get<int>(), 9);
    EXPECT_EQ(rows[0]["match"].get<std::string>(), "foo");
    EXPECT_TRUE(kept("foobar = FOO;", false).empty());
    rows = kept("foobar = FOO;", true);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0]["match"].get<std::string>(), "FOO");
    EXPECT_TRUE(kept("foobar = foobaz;", false).empty());
}

// The text of the first match says nothing about the next one of a regex.
TEST(ColumnContract, WordBoundaryAsksTheRegexForEveryMatch) {
    auto column = [](const std::string& line, const std::string& pattern) {
        nlohmann::json row;
        row["path"] = "/no/such/file";
        row["line"] = 1;
        row["column"] = 0;
        row["match"] = "foo";
        row["context"] = {{"start_line", 1}, {"lines", {line}}};
        const RE2 re("(?m)" + pattern);
        auto rows = grep_filters::apply_word_boundary(
            nlohmann::json::array({row}), {pattern}, false, &re);
        return rows.empty() ? -1 : rows[0]["column"].get<int>();
    };
    EXPECT_EQ(column("foobar foo", "^foo"), -1);
    EXPECT_EQ(column("foobaz bar", "foo|bar"), 7);
    EXPECT_EQ(column("foobar", "x*"), -1);
    EXPECT_EQ(column("a foobar", "foo|foobar"), 2);
    EXPECT_EQ(column("a foo\r\n", "foo$"), 2);
    EXPECT_EQ(column("foobar foo", "\\Qfoo"), 7);
}

// Rows are merged by line, so the row of one pattern stands for all of them.
TEST(ColumnContract, WordBoundaryAsksEveryPattern) {
    nlohmann::json row;
    row["path"] = "/no/such/file";
    row["line"] = 1;
    row["column"] = 0;
    row["match"] = "foo";
    row["context"] = {{"start_line", 1}, {"lines", {"foobar bar"}}};
    auto rows = grep_filters::apply_word_boundary(
        nlohmann::json::array({row}), {"foo", "bar"}, false);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0]["column"].get<int>(), 7);
    EXPECT_EQ(rows[0]["match"].get<std::string>(), "bar");
}

TEST(CliJsonText, ReplacesBytesThatAreNotUtf8) {
    EXPECT_EQ(json_text(nlohmann::json("caf\xE9")), "\"caf\xEF\xBF\xBD\"");
}

TEST(ColumnContract, AstCommentClassifierIsZeroBased) {
    // "int y; // c": the `//` opener is at byte offset 7 (0-based). The
    // classifier used to treat the column as 1-based and inspected offset 6.
    EXPECT_TRUE(af::match_is_in_comment("int y; // c", 7, LangId::Cpp));
    EXPECT_FALSE(af::match_is_in_comment("int y; // c", 4, LangId::Cpp));  // 'y'
}

TEST(ColumnContract, AstStringClassifierIsZeroBased) {
    // `x = "foo";`: byte offset 9 is the `;` — code, not string. A 1-based
    // reading inspects offset 8 (the closing quote) and misclassifies.
    EXPECT_FALSE(af::match_is_in_string_literal("x = \"foo\";", 9));
    EXPECT_TRUE(af::match_is_in_string_literal("x = \"foo\";", 5));  // 'f'
}

TEST(ColumnContract, UnknownColumnSentinelIsMinusOne) {
    // -1 means "position not recorded"; 0 is a real (first-byte) position.
    EXPECT_FALSE(af::match_is_in_string_literal("x = \"foo\";", -1));
    // Column 0 on a comment line: first byte of `// x` IS in a comment.
    EXPECT_TRUE(af::match_is_in_comment("// x", 0, LangId::Cpp));
}

// -- S12.4: meta-regex full-scan filters, flag effects, result paging --------
//
// These tests drive the built `lci` binary against a temp corpus: the
// defects they pin live in run_search's plumbing (the pure-meta regex
// full-scan path, silently-ignored flags, the pre-filter 500-row cap), which
// pure-unit tests over the filter helpers cannot observe.

// Writes `content` to `root/rel`, creating parent directories.
void write_corpus_file(const std::filesystem::path& root,
                       const std::string& rel, const std::string& content) {
    const auto p = root / rel;
    std::filesystem::create_directories(p.parent_path());
    std::ofstream f(p);
    f << content;
}

// Runs `lci <args...> -r <root>`, capturing stdout. Returns run_capture's
// spawn/exit-status bool; `out` receives stdout.
bool run_lci_search(const std::filesystem::path& lci_bin,
                    const std::filesystem::path& root,
                    std::vector<std::string> args, std::string& out) {
    args.push_back("-r");
    args.push_back(root.string());
    return subprocess::run_capture(args, "", out);
}

void shutdown_lci_server(const std::filesystem::path& lci_bin,
                         const std::filesystem::path& root) {
    std::string ignored;
    subprocess::run_capture(
        {lci_bin.string(), "shutdown", "-r", root.string()}, "", ignored);
}

TEST(CliDefTest, SaysHowManyDefinitionsAreNotShown) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_def_max_");
    fs::create_directories(root);
    std::string source = "package a\n\n";
    for (int i = 0; i < 103; ++i) {
        const std::string type = "T" + std::to_string(i);
        source += "type " + type + " struct{}\n\nfunc (t " + type +
                  ") Write() {}\n\n";
    }
    write_corpus_file(root, "a.go", source);

    std::string out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "def", "Write"}, out));
    EXPECT_NE(out.find("... 3 of 103 definitions not shown; all of them: "
                       "lci def Write --max 103"),
              std::string::npos)
        << out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root, {lci_bin.string(), "def", "Write", "--max", "103"},
        out));
    EXPECT_EQ(std::count(out.begin(), out.end(), '\n'), 103) << out;
    EXPECT_EQ(out.find("not shown"), std::string::npos) << out;

    // Not defined here: says where it is imported.
    for (int i = 0; i < 12; ++i) {
        write_corpus_file(root, "m" + std::to_string(i) + ".py",
                          "from joblib import dump\n");
    }
    shutdown_lci_server(lci_bin, root);
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "def", "dump"}, out));
    EXPECT_NE(out.find("... and 2 more; all uses: lci refs dump --max 12"),
              std::string::npos)
        << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CliDefTest, SaysWhichPlacesOnlyDeclare) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_def_prototype_");
    fs::create_directories(root);
    write_corpus_file(root, "a.h", "int Find(int);\nint Seek(int);\n");
    write_corpus_file(root, "b.cc",
                      "int Seek(int a) { return a; }\n"
                      "int Find(int a) { return Seek(a); }\n");

    std::string out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "def", "Find"}, out));
    const size_t defined = out.find("b.cc:2 [function] int Find(int a)");
    const size_t declared =
        out.find("a.h:1 [function declaration] int Find(int);");
    EXPECT_NE(defined, std::string::npos) << out;
    EXPECT_NE(declared, std::string::npos) << out;
    EXPECT_LT(defined, declared) << out;

    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "browse", "a.h"}, out));
    EXPECT_NE(out.find("1: function declaration int Find(int);"),
              std::string::npos)
        << out;
    EXPECT_EQ(out.find("without a body"), std::string::npos) << out;

    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "tree", "Find"}, out));
    EXPECT_NE(out.find("Seek"), std::string::npos) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CliDefTest, FindsAnAbstractClassAndItsHierarchy) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_def_abstract_");
    fs::create_directories(root);
    write_corpus_file(root, "base.ts",
                      "export class Base {}\n"
                      "export interface I { area(): number }\n");
    write_corpus_file(root, "s.ts",
                      "import { Base, I } from './base';\n"
                      "/** Has an area. */\n"
                      "export abstract class S extends Base implements I {\n"
                      "  abstract area(): number;\n"
                      "}\n"
                      "abstract class Local extends S {}\n");
    write_corpus_file(root, "t.ts",
                      "import { S } from './s';\n"
                      "class T extends S { area() { return 1; } }\n");

    std::string out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "def", "S"}, out));
    EXPECT_NE(out.find("s.ts:3 [class] export abstract class S extends Base "
                       "implements I {"),
              std::string::npos)
        << out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "def", "Local"}, out));
    EXPECT_NE(out.find("s.ts:6 [class] abstract class Local extends S {}"),
              std::string::npos)
        << out;

    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "browse", "s.ts", "--json", "--levels",
         "name,summary,related"},
        out));
    const auto answer = nlohmann::json::parse(out, nullptr, false);
    ASSERT_FALSE(answer.is_discarded()) << out;
    std::map<std::string, nlohmann::json> classes;
    for (const auto& symbol : answer["symbols"]) {
        if (symbol["type"] == "class") {
            classes[symbol["name"].get<std::string>()] = symbol;
        }
    }
    ASSERT_TRUE(classes.contains("S")) << out;
    ASSERT_TRUE(classes.contains("Local")) << out;
    const auto related = [&](const char* name, const char* relation) {
        const auto hierarchy =
            classes[name].value("type_hierarchy", nlohmann::json::object());
        const auto names =
            hierarchy.value(relation, std::vector<std::string>{});
        return std::set<std::string>(names.begin(), names.end());
    };
    using Names = std::set<std::string>;
    EXPECT_EQ(related("S", "extends"), Names{"Base"}) << out;
    EXPECT_EQ(related("S", "implements"), Names{"I"}) << out;
    EXPECT_EQ(related("S", "extended_by"), (Names{"Local", "T"})) << out;
    EXPECT_EQ(related("Local", "extends"), Names{"S"}) << out;
    EXPECT_NE(classes["S"].dump().find("Has an area."), std::string::npos)
        << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(SearchMetaRegexTest, TextModePrintsTextNotJson) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_meta_text_");
    fs::create_directories(root);
    write_corpus_file(root, "alpha.cpp", "12345\n");

    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "search", "-E", "^\\d{5}$"}, out));
    // Text mode must render the text listing, not a raw JSON envelope.
    EXPECT_EQ(out.find("\"results\""), std::string::npos) << out;
    EXPECT_NE(out.find("alpha.cpp"), std::string::npos) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(SearchMetaRegexTest, HonorsPathScopeAndExclude) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_meta_scope_");
    fs::create_directories(root);
    write_corpus_file(root, "keep/alpha.cpp", "12345\n");
    write_corpus_file(root, "drop/beta.cpp", "67890\n");

    // Path scope: only keep/ is searched.
    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "search", "-E", "^\\d{5}$",
         (root / "keep").string()},
        out));
    EXPECT_NE(out.find("alpha.cpp"), std::string::npos) << out;
    EXPECT_EQ(out.find("beta.cpp"), std::string::npos) << out;

    // --exclude drops the drop/ file.
    out.clear();
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "search", "-E", "^\\d{5}$", "--exclude", "drop"},
        out));
    EXPECT_NE(out.find("alpha.cpp"), std::string::npos) << out;
    EXPECT_EQ(out.find("beta.cpp"), std::string::npos) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(SearchMetaRegexTest, HonorsMaxCount) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_meta_maxc_");
    fs::create_directories(root);
    write_corpus_file(root, "gamma.cpp", "11111\n22222\n33333\n");

    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "search", "-E", "^\\d{5}$", "--max-count", "1"},
        out));
    EXPECT_NE(out.find("Found 1 results"), std::string::npos) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(SearchMetaRegexTest, DollarAnchorHoldsOnCrlfFiles) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_meta_crlf_");
    fs::create_directories(root);
    // Binary mode: the bytes on disk are CRLF on every platform.
    std::ofstream(root / "crlf.cpp", std::ios::binary)
        << "12345\r\nseed678\r\nother\r\n";

    // A pure-meta pattern takes the full-scan path; a literal seed takes the
    // server path, whose rows are re-matched by regex_filter_results.
    for (const char* pattern : {"^\\d{5}$", "^seed\\d+$"}) {
        std::string out;
        ASSERT_TRUE(run_lci_search(lci_bin, root,
                                   {lci_bin.string(), "search", "-E", pattern},
                                   out));
        EXPECT_NE(out.find("Found 1 results"), std::string::npos)
            << pattern << "\n" << out;
    }

    // Invert mode: the two anchored lines are matches, only `other` is left.
    std::string inverted;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "search", "-E", "--invert-match",
         "^(\\d{5}|seed\\d+)$"},
        inverted));
    EXPECT_NE(inverted.find("other"), std::string::npos) << inverted;
    EXPECT_EQ(inverted.find("seed678"), std::string::npos) << inverted;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// Every flag that parses must change the output. Corpus: `token` appears
// twice in alpha.cpp (plus one plain line) and once in beta.cpp (plus one
// plain line), so each flag has an observable effect.
class SearchFlagEffectTest : public ::testing::Test {
  protected:
    std::filesystem::path lci_bin;
    std::filesystem::path root;

    void SetUp() override {
        lci_bin = lci::test::lci_binary_path();
        ASSERT_TRUE(std::filesystem::exists(lci_bin)) << lci_bin;
        root = lci::test::unique_temp_dir("lci_search_flags_");
        std::filesystem::create_directories(root);
        write_corpus_file(root, "alpha.cpp",
                          "int token_alpha_one;\n"
                          "int token_alpha_two;\n"
                          "plain alpha line\n");
        write_corpus_file(root, "beta.cpp",
                          "int token_beta_one;\n"
                          "plain beta line\n");
    }

    void TearDown() override {
        shutdown_lci_server(lci_bin, root);
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    nlohmann::json search_json(std::vector<std::string> extra) {
        std::vector<std::string> args = {lci_bin.string(), "search", "token",
                                         "--json"};
        args.insert(args.end(), extra.begin(), extra.end());
        std::string out;
        EXPECT_TRUE(run_lci_search(lci_bin, root, args, out));
        return nlohmann::json::parse(out);
    }
};

// The corpus is no git repository: an empty report would read as "no findings".
TEST_F(SearchFlagEffectTest, GitAnalyzeWithoutARepositoryFails) {
    std::string out;
    EXPECT_FALSE(run_lci_search(
        lci_bin, root, {lci_bin.string(), "git-analyze"}, out))
        << out;
}

// The signature of a function mostly says what it is: `func`, `def`, `pub fn`.
TEST_F(SearchFlagEffectTest, TheWordForAFunctionIsPrintedOnce) {
    write_corpus_file(root, "a.go",
                      "package a\n\nfunc signinUser(name string) {}\n");
    write_corpus_file(root, "b.ts",
                      "export function signinUser(name: string) {}\n");
    write_corpus_file(root, "c.rs", "pub fn signin_user(name: i32) {}\n");
    write_corpus_file(root, "d.cpp", "int signinUser(int name) { return 1; }\n");
    // A name that is also a part of the keyword.
    write_corpus_file(root, "e.go", "package a\n\nfunc un() {}\n");
    for (const auto& command : std::vector<std::vector<std::string>>{
             {"search", "signin user"},
             {"dict", "signin user"},
             {"name-check", "signinUser"}}) {
        std::vector<std::string> args = {lci_bin.string()};
        args.insert(args.end(), command.begin(), command.end());
        std::string out;
        // name-check exits with 1 on a finding; only the text matters here.
        run_lci_search(lci_bin, root, args, out);
        EXPECT_NE(out.find("a.go:3: func signinUser("), std::string::npos)
            << command.front() << "\n" << out;
        EXPECT_NE(out.find("c.rs:1: pub fn signin_user("), std::string::npos)
            << command.front() << "\n" << out;
        EXPECT_NE(out.find("d.cpp:1: function int signinUser("),
                  std::string::npos)
            << command.front() << "\n" << out;
        EXPECT_EQ(out.find("function function"), std::string::npos)
            << command.front() << "\n" << out;
    }
    std::string out;
    run_lci_search(lci_bin, root, {lci_bin.string(), "inspect", "un"}, out);
    EXPECT_NE(out.find("e.go:3: func un("), std::string::npos) << out;
}

TEST_F(SearchFlagEffectTest, UnknownRankByOrContextFilterFails) {
    for (const auto& [flag, value] :
         {std::pair<std::string, std::string>{"--rank-by", "recencey"},
          {"--rank-by", "proximity"},
          {"--rank-by", "similarity"},
          {"--context-filter", "nowhere"}}) {
        std::string out;
        EXPECT_FALSE(run_lci_search(
            lci_bin, root,
            {lci_bin.string(), "search", "token", flag, value}, out))
            << out;
    }
}


TEST_F(SearchFlagEffectTest, IncludeFiltersResults) {
    auto j = search_json({"--include", "alpha"});
    ASSERT_TRUE(j.contains("results"));
    EXPECT_EQ(j.value("count", -1), 2) << j.dump();
    for (const auto& row : j["results"]) {
        const std::string path = row["result"].value("path", "");
        EXPECT_NE(path.find("alpha.cpp"), std::string::npos) << path;
    }
}

TEST_F(SearchFlagEffectTest, InvertMatchChangesOutput) {
    auto j = search_json({"--invert-match"});
    EXPECT_EQ(j.value("mode", ""), "invert-match") << j.dump();
    bool saw_plain = false;
    for (const auto& row : j["results"]) {
        if (row.value("match", "").find("plain") != std::string::npos) {
            saw_plain = true;
        }
    }
    EXPECT_TRUE(saw_plain) << j.dump();
}

TEST_F(SearchFlagEffectTest, CountChangesOutput) {
    auto j = search_json({"--count"});
    EXPECT_EQ(j.value("mode", ""), "count") << j.dump();
    int total = 0;
    for (const auto& row : j["results"]) {
        ASSERT_TRUE(row.contains("count")) << row.dump();
        total += row.value("count", 0);
    }
    EXPECT_EQ(total, 3) << j.dump();
}

TEST_F(SearchFlagEffectTest, FilesWithMatchesChangesOutput) {
    auto j = search_json({"-l"});
    EXPECT_EQ(j.value("mode", ""), "files-with-matches") << j.dump();
    EXPECT_EQ(j["results"].size(), 2u) << j.dump();
    for (const auto& row : j["results"]) {
        EXPECT_TRUE(row.contains("path")) << row.dump();
        EXPECT_FALSE(row.contains("line")) << row.dump();
    }
}

TEST_F(SearchFlagEffectTest, MaxCountCapsPerFile) {
    auto baseline = search_json({});
    EXPECT_EQ(baseline.value("count", -1), 3) << baseline.dump();
    auto j = search_json({"--max-count", "1"});
    EXPECT_EQ(j.value("count", -1), 2) << j.dump();  // one per file
}

TEST(SearchPagingTest, MatchBeyondRow500IsReturned) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_search_paging_");
    fs::create_directories(root);

    // 600 filler hits push the unique-tail hit to row 601 — past the old
    // hard 500-row client cap.
    std::string content;
    for (int i = 0; i < 600; ++i) {
        content += "needle filler line " + std::to_string(i) + "\n";
    }
    content += "needle_unique_tail\n";
    write_corpus_file(root, "big.cpp", content);

    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "search", "needle", "--json"}, out));
    auto j = nlohmann::json::parse(out);
    EXPECT_EQ(j.value("count", -1), 601) << out.substr(0, 400);
    EXPECT_NE(out.find("needle_unique_tail"), std::string::npos);

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// -- S12.6: alternation branch without a literal seed --------------------------
//
// `lci search -E 'foobar|ab'`: the "ab" branch has no >=3-char literal, so
// trigram seed extraction yields {"foobar"} only. Pre-fix, lines matching
// only the "ab" branch were silently absent from -E results with no
// diagnostic (certified-absence class: wrong answer, not slow). The fix
// must either fail loudly or fall back to a full scan for the pattern.

TEST(AlternationSeedTest, UnseededBranchMatchesRgSemantics) {
    // rg is NOT installed on this host, so the expected line set is pinned
    // from rg's documented semantics: `rg -e 'foobar|ab'` reports every
    // line matching either alternative — one row per matching line, so
    // both alpha.cpp:1 (foobar branch) and beta.cpp:1 (ab branch only).
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_alt_seed_");
    fs::create_directories(root);
    write_corpus_file(root, "alpha.cpp", "int foobar_alpha = 1;\n");
    write_corpus_file(root, "beta.cpp",
                      "ab short branch hit\n"
                      "plain line\n");

    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "search", "-E", "foobar|ab", "--json"}, out));
    auto j = nlohmann::json::parse(out);
    ASSERT_TRUE(j.contains("results")) << out;

    std::set<std::pair<std::string, int>> hits;
    for (const auto& row : j["results"]) {
        const auto& r = row.contains("result") ? row["result"] : row;
        // Rows carry cwd-relative paths; compare on the filename so the
        // pinned set reads as the rg-equivalent (file, line) pairs.
        hits.emplace(
            std::filesystem::path(r.value("path", "")).filename().string(),
            r.value("line", 0));
    }
    const std::set<std::pair<std::string, int>> expected = {
        {"alpha.cpp", 1}, {"beta.cpp", 1}};
    EXPECT_EQ(hits, expected)
        << "the 'ab' branch has no trigram seed; its match must still be "
           "reported (full-scan fallback), not silently dropped\n"
        << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// -- INC-4: `search --context-filter function|class` -------------------------
//
// Drives the built binary end to end (server + /search + CLI post-filter).
// At HEAD every row carried block_type="lines", so the post-filter kept
// nothing and `--context-filter function` returned 0 rows. The rows must
// carry the innermost enclosing block kind for the filter to have anything
// to match.

TEST(SearchContextFilterTest, FunctionKeepsFunctionBodyDropsTopLevel) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_ctxfilter_fn_");
    fs::create_directories(root);
    write_corpus_file(root, "w.cpp",
                      "class Widget {\n"
                      "public:\n"
                      "  int compute() {\n"
                      "    return MAGIC_TOKEN;\n"
                      "  }\n"
                      "};\n"
                      "\n"
                      "int free_fn() {\n"
                      "  return MAGIC_TOKEN;\n"
                      "}\n"
                      "\n"
                      "int g_top = MAGIC_TOKEN;\n");

    // Baseline: no filter -> all three MAGIC_TOKEN hits.
    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root, {lci_bin.string(), "search", "--json",
                        "MAGIC_TOKEN"},
        out));
    auto base = nlohmann::json::parse(out);
    EXPECT_EQ(base.value("count", 0), 3) << out;

    // function keeps the method body (line 4) and the free function body
    // (line 9) and drops the top-level line 12.
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "search", "--json", "--context-filter",
         "function", "MAGIC_TOKEN"},
        out));
    auto fn = nlohmann::json::parse(out);
    EXPECT_EQ(fn.value("count", 0), 2) << out;
    for (const auto& row : fn["results"]) {
        const auto& r = row.contains("result") ? row["result"] : row;
        const std::string bt = r.at("context").value("block_type", "");
        EXPECT_TRUE(bt == "function" || bt == "method")
            << "function filter kept a non-function block_type: " << bt;
    }

    // class drops every hit: the class-body match is the method, not the
    // class itself. This is the discrimination arm — a block_type that
    // claimed "class" for a method body would wrongly keep it.
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "search", "--json", "--context-filter", "class",
         "MAGIC_TOKEN"},
        out));
    auto cls = nlohmann::json::parse(out);
    EXPECT_EQ(cls.value("count", 0), 0) << out;

    // top-level keeps only the line outside any function/class.
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "search", "--json", "--context-filter",
         "top-level", "MAGIC_TOKEN"},
        out));
    auto top = nlohmann::json::parse(out);
    EXPECT_EQ(top.value("count", 0), 1) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// -- S12.5: real JSON output, honest --stats, guarded lookups, paged symbols --

TEST(CommandsJsonTest, RefsJsonPrintsValidJsonAndExitsZero) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_refs_json_");
    fs::create_directories(root);
    write_corpus_file(root, "helper.cpp", "int helper_fn() { return 7; }\n");
    write_corpus_file(root, "user.cpp",
                      "int use_it() { return helper_fn(); }\n");

    std::string out;
    EXPECT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "refs", "helper_fn", "--json"}, out))
        << "refs --json must exit 0";
    nlohmann::json j;
    EXPECT_NO_THROW(j = nlohmann::json::parse(out)) << out;
    ASSERT_TRUE(j.is_object()) << out;
    ASSERT_TRUE(j.contains("references") && j["references"].is_array())
        << out;
    EXPECT_FALSE(j["references"].empty()) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CommandsJsonTest, BrowseStatsReportsStats) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_browse_stats_");
    fs::create_directories(root);
    write_corpus_file(root, "alpha.cpp",
                      "int alpha_one() { return 1; }\n"
                      "int alpha_two() { return 2; }\n");

    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "browse", "alpha.cpp", "--stats"}, out));
    EXPECT_NE(out.find("Stats:"), std::string::npos) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CommandsTextTest, BrowseNamesWhatItLeftOutAndTheCommandForIt) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_browse_cut_");
    fs::create_directories(root);
    std::string src = "int first() { int local_one = 1; return local_one; }\n";
    for (int i = 0; i < 110; ++i) {
        src += "int f" + std::to_string(i) + "() { return 0; }\n";
    }
    write_corpus_file(root, "alpha.cpp", src);

    std::string out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "browse", "alpha.cpp"}, out));
    EXPECT_NE(out.find("11 of 111 symbols not shown; all of them: lci browse "
                       "'alpha.cpp' --max 111"),
              std::string::npos)
        << out;
    EXPECT_NE(out.find("1 local variable left out; with them: lci browse "
                       "'alpha.cpp' --locals --max 112"),
              std::string::npos)
        << out;
    EXPECT_EQ(out.find("f109"), std::string::npos) << out;

    // Asked with the locals, the command keeps them.
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "browse", "alpha.cpp", "--locals"}, out));
    EXPECT_NE(out.find("12 of 112 symbols not shown; all of them: lci browse "
                       "'alpha.cpp' --locals --max 112"),
              std::string::npos)
        << out;

    // The command it names gives the rest.
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "browse", "alpha.cpp",
                                "--locals", "--max", "112"},
                               out));
    EXPECT_NE(out.find("f109"), std::string::npos) << out;
    EXPECT_NE(out.find("local_one"), std::string::npos) << out;
    EXPECT_EQ(out.find("not shown"), std::string::npos) << out;
    EXPECT_EQ(out.find("left out"), std::string::npos) << out;

    // --sort reaches the server: complete or cut, the order is the asked one.
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "browse", "alpha.cpp",
                                "--sort", "name", "--max", "3"},
                               out));
    EXPECT_NE(out.find(" f0()"), std::string::npos) << out;
    EXPECT_NE(out.find(" f1()"), std::string::npos) << out;
    EXPECT_NE(out.find(" f10()"), std::string::npos) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CommandsTextTest, UnresolvedCallsAreNotReportedAsZero) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_probable_");
    fs::create_directories(root);
    write_corpus_file(root, "Service.cs",
                      "public class Service\n{\n"
                      "    public void MoveProcess(int id) { }\n}\n");
    write_corpus_file(root, "Host.cs",
                      "public class Host\n{\n"
                      "    public void Go() { Find().MoveProcess(1); }\n}\n");

    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root, {lci_bin.string(), "callers", "MoveProcess"}, out));
    EXPECT_NE(out.find("no confirmed caller; 1 probable call site"),
              std::string::npos)
        << out;
    EXPECT_EQ(out.find("0 callers"), std::string::npos) << out;

    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "inspect", "MoveProcess", "--levels", "meta"},
        out));
    EXPECT_NE(out.find("none confirmed incoming + 1 probable"),
              std::string::npos)
        << out;
    EXPECT_EQ(out.find("0 incoming"), std::string::npos) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CommandsJsonTest, MissingDefinitionsKeyIsClearErrorNotException) {
    // A callers report missing "definitions" must be reported as a clear
    // error, not crash with a nlohmann::json exception.
    const nlohmann::json report = {{"total_callers", 0},
                                   {"total_call_sites", 0},
                                   {"callers", nlohmann::json::array()}};
    std::string error;
    EXPECT_FALSE(callers_report_valid(report, error));
    EXPECT_NE(error.find("definitions"), std::string::npos) << error;

    const nlohmann::json ok = {{"definitions", nlohmann::json::array()},
                               {"summary", "0 callers, 0 call sites"},
                               {"total_callers", 0},
                               {"total_call_sites", 0},
                               {"callers", nlohmann::json::array()}};
    error.clear();
    EXPECT_TRUE(callers_report_valid(ok, error)) << error;
}

TEST(SymbolsPagingTest, FileGlobReturnsAllMatchesBeyondFirstServerPage) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_symbols_paging_");
    fs::create_directories(root);

    // 2000 symbols in one .ts file: four full 500-row server pages. A
    // client that reads only the first page reports 1500 of them absent.
    std::string content;
    for (int i = 0; i < 2000; ++i) {
        content += "export function sym_page_" + std::to_string(i) +
                   "(): void {}\n";
    }
    write_corpus_file(root, "many.ts", content);

    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "symbols", "--file", "*.ts", "--json", "-m",
         "5000"},
        out));
    auto j = nlohmann::json::parse(out);
    EXPECT_EQ(j.value("total", -1), 2000) << out.substr(0, 400);
    ASSERT_TRUE(j.contains("symbols") && j["symbols"].is_array()) << out;
    EXPECT_EQ(j["symbols"].size(), 2000u) << out.substr(0, 400);
    bool saw_last = false;
    for (const auto& s : j["symbols"]) {
        if (s.value("name", "") == "sym_page_1999") saw_last = true;
    }
    EXPECT_TRUE(saw_last) << "symbol past the 500-row page must be returned";

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// `--max 1` read the whole symbol table, one 500-row page at a time, and the
// server collects and sorts every symbol again for each page: 115 requests and
// two seconds for one row of redis.
TEST(SymbolsPagingTest, AsksTheServerForNoMoreThanMax) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_symbols_max_");
    fs::create_directories(root);

    constexpr int kFiles = 20;
    constexpr int kPerFile = 500;
    constexpr int kTotal = kFiles * kPerFile;
    for (int f = 0; f < kFiles; ++f) {
        std::string content;
        for (int i = 0; i < kPerFile; ++i) {
            // Ties and differences in every sort key.
            content += "export function sym_" + std::to_string((i * 7) % 500) +
                       "_" + std::to_string(f) + "(" +
                       (i % 3 == 0 ? "a: number" : "") + "): void {}\n";
        }
        write_corpus_file(root, "part" + std::to_string(f) + ".ts", content);
    }

    // Only a call without the glob lists this one, first in every sort order.
    write_corpus_file(root, "a.ts",
                      "export function a(x: number, y: number): void {}\n");

    struct Listing {
        std::string glob;  // empty = no --file
        int total;
    };
    const Listing listings[] = {{"", kTotal + 1}, {"part*.ts", kTotal}};

    auto list = [&](const Listing& of, const std::string& sort, int max) {
        std::vector<std::string> args = {lci_bin.string(), "symbols", "--json",
                                         "--sort", sort, "-m",
                                         std::to_string(max)};
        if (!of.glob.empty()) {
            args.insert(args.end(), {"--file", of.glob});
        }
        std::string out;
        EXPECT_TRUE(run_lci_search(lci_bin, root, args, out)) << out;
        return nlohmann::json::parse(out);
    };

    for (const Listing& of : listings) {
        SCOPED_TRACE("--file '" + of.glob + "'");
        // The rows are the head of the whole sorted list, also past one page.
        for (const std::string sort : {"name", "line", "params"}) {
            const auto all = list(of, sort, of.total);
            ASSERT_EQ(all.at("symbols").size(), static_cast<size_t>(of.total));
            EXPECT_FALSE(all.at("has_more").get<bool>());
            for (const int max : {1, 500, 700}) {
                const auto head = list(of, sort, max);
                ASSERT_EQ(head.at("symbols").size(), static_cast<size_t>(max));
                EXPECT_EQ(head.at("total"), of.total);
                EXPECT_EQ(head.at("showing"), max);
                EXPECT_TRUE(head.at("has_more").get<bool>());
                for (int i = 0; i < max; ++i) {
                    ASSERT_EQ(head.at("symbols")[i], all.at("symbols")[i])
                        << sort << " max " << max << " row " << i;
                }
            }
        }

        // One page against twenty. Best of five, by turns, and a ratio: load on
        // the machine slows both sides.
        auto timed = [&](int max) {
            const auto start = std::chrono::steady_clock::now();
            list(of, "name", max);
            return std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - start)
                .count();
        };
        double one = timed(1);
        double all = timed(of.total);
        for (int i = 1; i < 5; ++i) {
            one = std::min(one, timed(1));
            all = std::min(all, timed(of.total));
        }
        EXPECT_LT(one * 3, all) << "one row " << one << " ms, all rows " << all
                                << " ms";
    }

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(MemProfileTest, SizeTCountsFormatWithZu) {
    // Compile-time contract: size_t counts print with %zu, never %d/%ld.
    // -Wformat (in -Wall) rejects a mismatched conversion, so a %d/%ld
    // regression against a size_t argument fails the build, not the test.
    char buf[32];
    const size_t n = 42;
    std::snprintf(buf, sizeof(buf), "%zu", n);
    EXPECT_STREQ(buf, "42");
}

// -- S9: debug/status must report only numbers from the running server -------
//
// These tests drive the built `lci` binary. The defects they pin: `debug
// info` printed hardcoded zeros as measurements, and `status` read the CLI's
// own /proc/self instead of the server and auto-spawned one when absent.

// Starts (or reuses) the index server for `root` by running one search, so
// the follow-up debug/status invocation observes a populated index.
void ensure_lci_server_indexed(const std::filesystem::path& lci_bin,
                               const std::filesystem::path& root) {
    write_corpus_file(root, "main.go",
                      "package main\n\nfunc main() { helper() }\n\nfunc "
                      "helper() {}\n");
    std::string out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "search", "helper"}, out))
        << out;
}

TEST(CliDebugInfoTest, NeverPrintsFabricatedZerosAgainstPopulatedIndex) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_s9_debug_zeros_");
    fs::create_directories(root);
    ensure_lci_server_indexed(lci_bin, root);

    std::string out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "debug", "info"}, out))
        << out;
    // Hardcoded-zero fabrication banned outright: these strings must never
    // appear against a populated index.
    EXPECT_EQ(out.find("Total Symbols: 0"), std::string::npos) << out;
    EXPECT_EQ(out.find("0 files processed"), std::string::npos) << out;
    // The server counts no searches, so neither text report gives a number.
    EXPECT_EQ(out.find("Searches:"), std::string::npos) << out;
    EXPECT_EQ(out.find("search time"), std::string::npos) << out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "status", "--verbose"}, out))
        << out;
    EXPECT_NE(out.find("Detailed Information"), std::string::npos) << out;
    EXPECT_EQ(out.find("Search Statistics"), std::string::npos) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CliDebugInfoTest, NoServerExitsNonZeroWithServerNotRunning) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_s9_debug_nosrv_");
    fs::create_directories(root);

    std::string out;
    EXPECT_FALSE(run_lci_search(lci_bin, root,
                                {lci_bin.string(), "debug", "info"}, out))
        << out;
    EXPECT_NE(out.find("server not running"), std::string::npos) << out;

    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CliDebugValidateTest, RunsRealChecksAgainstPopulatedIndex) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_validate_srv_");
    fs::create_directories(root);
    ensure_lci_server_indexed(lci_bin, root);

    std::string out;
    EXPECT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "debug", "validate"}, out))
        << out;
    for (const char* check :
         {"file_map_bijective", "symbol_file_ids", "symbol_ref_counts",
          "symbols_by_file_index", "reference_endpoints",
          "reference_adjacency", "stats_totals"}) {
        EXPECT_NE(out.find(check), std::string::npos) << check << "\n" << out;
    }
    // main.go is the one indexed file.
    EXPECT_NE(out.find("file_map_bijective       checked        1"),
              std::string::npos)
        << out;
    EXPECT_NE(out.find("No violations in"), std::string::npos) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CliDebugValidateTest, NoServerExitsNonZeroWithServerNotRunning) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_validate_nosrv_");
    fs::create_directories(root);

    std::string out;
    EXPECT_FALSE(run_lci_search(lci_bin, root,
                                {lci_bin.string(), "debug", "validate"}, out))
        << out;
    EXPECT_NE(out.find("server not running"), std::string::npos) << out;

    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CliDebugExportTest, WritesNoSearchCounts) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_export_srv_");
    fs::create_directories(root);
    ensure_lci_server_indexed(lci_bin, root);

    const auto file = root / "export.json";
    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "debug", "export", "-o", file.string()}, out))
        << out;
    std::ifstream in(file);
    const auto exported = nlohmann::json::parse(in);
    in.close();
    EXPECT_EQ(exported.value("file_count", -1), 1) << exported.dump();
    // The server counts no searches.
    EXPECT_FALSE(exported.contains("search_count")) << exported.dump();
    EXPECT_FALSE(exported.contains("avg_search_time_ms")) << exported.dump();

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CliDebugExportTest, NoServerExitsNonZeroWithServerNotRunning) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_s9_export_nosrv_");
    fs::create_directories(root);

    std::string out;
    EXPECT_FALSE(run_lci_search(
        lci_bin, root,
        {lci_bin.string(), "debug", "export", "-o",
         (root / "export.json").string()},
        out))
        << out;
    EXPECT_NE(out.find("server not running"), std::string::npos) << out;
    // A zeroed "local snapshot" record must not be written either.
    EXPECT_FALSE(fs::exists(root / "export.json"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(CliStatusTest, NoServerPrintsNotRunningAndSpawnsNothing) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_s9_status_nosrv_");
    fs::create_directories(root);

    const std::string socket_path =
        lci::get_socket_path_for_root(fs::absolute(root).string());
    std::error_code ec;
    fs::remove(socket_path, ec);  // no stale socket from an earlier run

    std::string out;
    EXPECT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "status"}, out))
        << out;
    EXPECT_NE(out.find("not running"), std::string::npos) << out;
    // `lci status` is a query, not a supervisor: it must not spawn a server.
    EXPECT_FALSE(fs::exists(socket_path))
        << "status spawned a server socket at " << socket_path;

    fs::remove_all(root, ec);
}

TEST(CliStatusTest, ThreadsAndRssMatchServerStatusJson) {
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_s9_status_srv_");
    fs::create_directories(root);
    ensure_lci_server_indexed(lci_bin, root);

    // Reference values come from the SERVER ITSELF, queried in-process over
    // its socket — never through the CLI under test. The previous version
    // compared the text against `lci status --json`, which is
    // non-discriminating: pre-S9 both code paths read the CLI's own
    // /proc/self numbers, so the old test PASSED on the buggy binary.
    lci::Client client(
        lci::get_socket_path_for_root(fs::absolute(root).string()));
    std::string stats_err;
    const auto stats = client.get_stats(stats_err);
    ASSERT_TRUE(stats.has_value()) << stats_err;
    const int server_threads = stats->num_threads;
    const double server_rss_mb = stats->memory_rss_mb;

    std::string text_out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "status"}, text_out))
        << text_out;
    const auto threads_pos = text_out.find("Threads:");
    ASSERT_NE(threads_pos, std::string::npos) << text_out;
    const auto rss_pos = text_out.find("RSS:");
    ASSERT_NE(rss_pos, std::string::npos) << text_out;
    const double text_rss_mb = std::atof(text_out.c_str() + rss_pos + 4);

#ifdef _WIN32
    // live_thread_count() has no cheap reading on Windows, and a made-up number
    // would be worse than saying so: both sides must report it as absent.
    EXPECT_EQ(server_threads, -1);
    EXPECT_EQ(text_out.compare(text_out.find_first_not_of(" ", threads_pos + 8),
                               11, "unavailable"),
              0)
        << text_out;
#else
    const int text_threads = std::atoi(text_out.c_str() + threads_pos + 8);
    // The server is live, so a sanitizer's background thread or a worker can
    // appear between the two reads: compare within a small tolerance, as RSS
    // does below. The floor is what keeps this discriminating: the server runs
    // at least kMinServerWorkerThreads workers and the CLI's own process runs
    // a handful.
    EXPECT_NEAR(text_threads, server_threads, 4)
        << "text Threads: must be the server's /stats value\nserver threads: "
        << server_threads << "\ntext: " << text_out;
    EXPECT_GE(text_threads, static_cast<int>(lci::kMinServerWorkerThreads))
        << "text Threads: read the CLI's own /proc/self instead of the "
           "server's /stats\ntext: "
        << text_out;
#endif
    // Text prints RSS with %.1f and the live server's RSS can drift between
    // the in-process query and the CLI run; the tolerance covers display
    // rounding plus drift, while remaining far tighter than the CLI-vs-server
    // gap the bug produced (16 MB client vs hundreds of MB server).
    EXPECT_NEAR(text_rss_mb, server_rss_mb, 8.0)
        << "text RSS: must be the server's /stats value\nserver rss: "
        << server_rss_mb << "\ntext: " << text_out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// -- Endpoint discovery (docs/INTEGRATION.md "Discovery") ----------------------
//
// Third-party clients find a root's server with `lci status --json` and make
// sure one runs with `lci server -d --json`; both print the same endpoint
// record, and the address must be the one the server actually answers on.

TEST(CliDiscoveryTest, StatusJsonWithoutServerNamesTheAddress) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_disc_nosrv_");
    fs::create_directories(root);
    const std::string address =
        lci::get_socket_path_for_root(fs::absolute(root).string());
    std::error_code ec;
    fs::remove(address, ec);

    std::string out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "status", "--json"}, out))
        << out;
    auto j = nlohmann::json::parse(out);
    EXPECT_EQ(j["running"], false) << out;
    EXPECT_EQ(j["ready"], false);
    EXPECT_EQ(j["status"], "not running");
    EXPECT_EQ(j["address"], address) << out;
#ifdef _WIN32
    EXPECT_EQ(j["transport"], "tcp");
#else
    EXPECT_EQ(j["transport"], "unix");
#endif
    EXPECT_TRUE(j["root"].is_string());
    EXPECT_FALSE(fs::exists(address)) << "status --json spawned a server";
    fs::remove_all(root, ec);
}

TEST(CliDiscoveryTest, ServerDaemonJsonStartsOnceAndReportsEndpoint) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_disc_srv_");
    fs::create_directories(root);
    write_corpus_file(root, "main.go",
                      "package main\n\nfunc main() {}\n");
    const std::string address =
        lci::get_socket_path_for_root(fs::absolute(root).string());

    std::string out;
    ASSERT_TRUE(run_lci_search(
        lci_bin, root, {lci_bin.string(), "server", "-d", "--json"}, out))
        << out;
    auto started = nlohmann::json::parse(out);
    EXPECT_EQ(started["running"], true) << out;
    EXPECT_EQ(started["started"], true) << out;
    EXPECT_EQ(started["address"], address) << out;
    EXPECT_EQ(started["api_version"], lci::kHttpApiVersion) << out;
    EXPECT_EQ(started["stale"], false) << out;
    EXPECT_TRUE(started["build_id"].is_string());

    // The advertised address answers, and serves this root.
    lci::Client client(started["address"].get<std::string>());
    std::string err;
    auto ping = client.ping(err);
    ASSERT_TRUE(ping.has_value()) << err;
    EXPECT_EQ(ping->api_version, lci::kHttpApiVersion);

    // Idempotent: a second call reports the running server, spawns nothing.
    std::string again_out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "server", "-d", "--json"},
                               again_out))
        << again_out;
    auto again = nlohmann::json::parse(again_out);
    EXPECT_EQ(again["started"], false) << again_out;
    EXPECT_EQ(again["address"], address);

    // status --json carries the same endpoint record plus index numbers,
    // which exist once the index is built.
    ASSERT_TRUE(client.wait_for_ready(std::chrono::seconds(30), err)) << err;
    std::string status_out;
    ASSERT_TRUE(run_lci_search(lci_bin, root,
                               {lci_bin.string(), "status", "--json"},
                               status_out))
        << status_out;
    auto status = nlohmann::json::parse(status_out);
    EXPECT_EQ(status["running"], true) << status_out;
    EXPECT_EQ(status["status"], "ready");
    EXPECT_EQ(status["address"], address);
    EXPECT_EQ(status["transport"], started["transport"]);
    EXPECT_EQ(status["api_version"], lci::kHttpApiVersion);
    EXPECT_TRUE(status.contains("file_count")) << status_out;
    // The server counts no searches.
    EXPECT_FALSE(status.contains("search_count")) << status_out;
    EXPECT_FALSE(status.contains("avg_search_time_ms")) << status_out;

    // servers --json lists it with the same address and a transport.
    std::string servers_out;
    ASSERT_TRUE(subprocess::run_capture(
        {lci_bin.string(), "servers", "--json"}, "", servers_out))
        << servers_out;
    bool listed = false;
    for (const auto& s : nlohmann::json::parse(servers_out)) {
        if (s.value("address", "") == address) {
            listed = true;
            EXPECT_EQ(s["transport"], started["transport"]);
        }
    }
    EXPECT_TRUE(listed) << servers_out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// -- Context CLI (save/load through the real Unix-socket bridge) -------------
//
// These drive the built `lci` binary against a fresh randomized root. The
// first command in a test is a cold start: no server is running, so the CLI
// must spawn one and reach the MCP `context` tool over POST /mcp. The CLI is
// a thin client — it never parses, hydrates, persists or budget-accounts a
// manifest itself; those live in the MCP handlers.

namespace {

std::string read_file_to_string(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

}  // namespace

#ifndef _WIN32
namespace {

std::string shell_quote(const std::string& value) {
    std::string quoted = "'";
    for (char c : value) {
        if (c == '\'') {
            quoted += "'\\''";
        } else {
            quoted += c;
        }
    }
    quoted += "'";
    return quoted;
}

// Runs the CLI with stderr merged into stdout so a test can assert on the
// stderr diagnostic a nonzero exit carries. Returns the process exit code,
// or -1 when it could not be run. POSIX-only (popen reads the shell's status).
int run_cli_merged(const std::filesystem::path& lci_bin,
                   const std::vector<std::string>& args, std::string& out) {
    std::string command = shell_quote(lci_bin.string());
    for (const auto& arg : args) command += " " + shell_quote(arg);
    command += " 2>&1";

    FILE* pipe = ::popen(command.c_str(), "r");
    if (!pipe) return -1;
    std::array<char, 4096> buffer{};
    size_t read = 0;
    out.clear();
    while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
        out.append(buffer.data(), read);
    }
    const int status = ::pclose(pipe);
    if (status == -1) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

}  // namespace

TEST_F(SearchFlagEffectTest, UnknownRankByNamesTheValuesThatWork) {
    for (const char* value : {"proximity", "similarity"}) {
        std::string out;
        EXPECT_NE(run_cli_merged(lci_bin,
                                 {"search", "token", "--rank-by", value, "-r",
                                  root.string()},
                                 out),
                  0)
            << out;
        EXPECT_NE(out.find(value), std::string::npos) << out;
        EXPECT_NE(out.find("relevance | recency | file-type"),
                  std::string::npos)
            << out;
    }
}

TEST_F(SearchFlagEffectTest, AnEmptyAnswerNamesTheOptionThatMayHelp) {
    const auto run = [&](std::vector<std::string> args, bool with_stderr) {
        args.insert(args.begin(), "search");
        args.insert(args.end(), {"-r", root.string()});
        std::string out;
        if (with_stderr) {
            EXPECT_EQ(run_cli_merged(lci_bin, args, out), 0) << out;
        } else {
            args.insert(args.begin(), lci_bin.string());
            EXPECT_TRUE(subprocess::run_capture(args, "", out)) << out;
        }
        return out;
    };
    const auto names = [](const std::string& out, const char* option) {
        return out.find(option) != std::string::npos;
    };
    const std::string regex = "; -E reads", fold = "; -i ignores";

    auto out = run({"token\\w+"}, true);
    EXPECT_TRUE(names(out, regex.c_str())) << out;
    out = run({"TOKEN"}, true);
    EXPECT_TRUE(names(out, fold.c_str())) << out;
    EXPECT_FALSE(names(out, regex.c_str())) << out;

    // Nothing to advise: the option is given, or there are results.
    out = run({"absent", "-i"}, true);
    EXPECT_FALSE(names(out, "Note:")) << out;
    out = run({"TOKEN\\w+", "-E"}, true);
    EXPECT_FALSE(names(out, regex.c_str())) << out;
    EXPECT_TRUE(names(out, fold.c_str())) << out;
    out = run({"token"}, true);
    EXPECT_FALSE(names(out, "Note:")) << out;

    // The answer itself stays as it was.
    out = run({"TOKEN\\w+"}, false);
    EXPECT_FALSE(names(out, "Note:")) << out;
    out = run({"TOKEN\\w+", "--json"}, true);
    EXPECT_FALSE(names(out, "Note:")) << out;
}

// An option that lci does not have is refused by name, before anything runs.
TEST_F(SearchFlagEffectTest, RemovedOptionsAreRefusedByName) {
    for (const auto& command : std::vector<std::vector<std::string>>{
             {"list", "-d"},
             {"list", "--daemon"},
             {"search", "token", "--light"},
             {"search", "token", "--compare-search"},
             {"search", "token", "--template-strings"},
             {"search", "token", "--ids"},
             {"debug", "info", "--incremental"},
             {"debug", "info", "--inc"},
             {"debug", "validate", "--incremental"},
             {"debug", "validate", "--inc"},
             {"debug", "export", "--incremental"},
             {"debug", "export", "--inc"}}) {
        std::vector<std::string> args = {"-r", root.string()};
        args.insert(args.end(), command.begin(), command.end());
        std::string out;
        EXPECT_EQ(run_cli_merged(lci_bin, args, out), 1) << out;
        EXPECT_NE(out.find("The following argument was not expected: " +
                           command.back()),
                  std::string::npos)
            << command.back() << "\n" << out;
    }
}

#endif

class CliContextTest : public ::testing::Test {
  protected:
    std::filesystem::path lci_bin;
    std::filesystem::path root;

    void SetUp() override {
        lci_bin = lci::test::lci_binary_path();
        ASSERT_TRUE(std::filesystem::exists(lci_bin)) << lci_bin;
        root = lci::test::unique_temp_dir("lci_context_cli_");
        std::filesystem::create_directories(root);
        // A tiny real corpus so the hydrate path has an indexed namespace-
        // qualified symbol to resolve.
        write_corpus_file(root, "src/alpha.cpp",
                          "namespace demo {\n"
                          "int alpha() { return 1; }\n"
                          "int beta() { return alpha(); }\n"
                          "}  // namespace demo\n");
    }

    void TearDown() override {
        shutdown_lci_server(lci_bin, root);
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    std::vector<std::string> context_args(
        const std::string& sub, std::vector<std::string> extra = {}) {
        std::vector<std::string> args = {lci_bin.string(), "context", sub};
        args.insert(args.end(), extra.begin(), extra.end());
        return args;
    }
};

// Cold start: the first save spawns the daemon; a repeated --ref-json with a
// namespace-qualified symbol and a colon-containing path is authoritative
// (passed through verbatim, never re-split). The saved file is the compact
// Go-shape manifest, and the load over the same bridge returns JSON on stdout.
TEST_F(CliContextTest, SaveLoadRoundTripThroughSocketBridge) {
    const auto manifest = root / "round-trip.json";
    std::string out;
    ASSERT_TRUE(subprocess::run_capture(
        context_args(
            "save",
            {"--task", "resume demo work",
             "--ref-json",
             R"({"f":"src/alpha.cpp","s":"demo::alpha","role":"modify"})",
             "--ref-json",
             R"({"f":"dir:with:colons/x.cpp","role":"contract"})", "-o",
             manifest.string(), "-r", root.string()}),
        "", out))
        << out;

    // stdout is valid JSON suitable for piping.
    auto save_result = nlohmann::json::parse(out);
    EXPECT_EQ(save_result.value("saved", ""), manifest.string());
    EXPECT_EQ(save_result.value("ref_count", -1), 2);
    ASSERT_TRUE(std::filesystem::exists(manifest));

    auto body = nlohmann::json::parse(read_file_to_string(manifest));
    ASSERT_TRUE(body.contains("r")) << body.dump();
    ASSERT_EQ(body["r"].size(), 2u);
    EXPECT_EQ(body["r"][0].value("f", ""), "src/alpha.cpp");
    EXPECT_EQ(body["r"][0].value("s", ""), "demo::alpha");
    EXPECT_EQ(body["r"][0].value("role", ""), "modify");
    // The colon-containing path survives whole: --ref-json is authoritative.
    EXPECT_EQ(body["r"][1].value("f", ""), "dir:with:colons/x.cpp");

    // Root selection: the manifest records the root the command selected.
    ASSERT_TRUE(body.contains("p")) << body.dump();
    EXPECT_EQ(std::filesystem::weakly_canonical(body.value("p", "")).string(),
              std::filesystem::weakly_canonical(root).string());

    out.clear();
    ASSERT_TRUE(subprocess::run_capture(
        context_args("load",
                     {manifest.string(), "-r", root.string()}),
        "", out))
        << out;
    auto loaded = nlohmann::json::parse(out);
    EXPECT_NE(loaded.value("available", true), false);
    ASSERT_TRUE(loaded.contains("stats")) << loaded.dump();
    EXPECT_GE(loaded["stats"].value("refs_loaded", -1), 0);
}

// The --ref path:symbol:role shorthand is accepted only in its unambiguous
// three-non-empty-field form.
TEST_F(CliContextTest, RefShorthandAcceptsExactlyThreeFields) {
    const auto manifest = root / "shorthand.json";
    std::string out;
    ASSERT_TRUE(subprocess::run_capture(
        context_args("save",
                     {"--task", "t", "--ref", "src/alpha.cpp:alpha:verify",
                      "-o", manifest.string(), "-r", root.string()}),
        "", out))
        << out;
    auto body = nlohmann::json::parse(read_file_to_string(manifest));
    ASSERT_TRUE(body.contains("r"));
    ASSERT_EQ(body["r"].size(), 1u);
    EXPECT_EQ(body["r"][0].value("f", ""), "src/alpha.cpp");
    EXPECT_EQ(body["r"][0].value("s", ""), "alpha");
    EXPECT_EQ(body["r"][0].value("role", ""), "verify");
}

// Malformed --ref-json is refused before any server is contacted, and never
// silently dropped from the saved manifest.
TEST_F(CliContextTest, SaveRejectsMalformedRefJson) {
#ifndef _WIN32
    const auto manifest = root / "malformed.json";
    std::string merged;
    const int rc = run_cli_merged(
        lci_bin,
        {"context", "save", "--task", "t", "--ref-json", "{not json", "-o",
         manifest.string(), "-r", root.string()},
        merged);
    EXPECT_NE(rc, 0) << merged;
    EXPECT_NE(merged.find("--ref-json"), std::string::npos) << merged;
    EXPECT_FALSE(std::filesystem::exists(manifest));
#else
    std::string out;
    EXPECT_FALSE(subprocess::run_capture(
        context_args("save", {"--task", "t", "--ref-json", "{not json", "-o",
                              (root / "malformed.json").string(), "-r",
                              root.string()}),
        "", out));
#endif
}

// Ambiguous shorthand (a qualified `ns::name`, or any colon count other than
// the exact three-field form) is refused with guidance to --ref-json, and no
// manifest is written.
TEST_F(CliContextTest, RefShorthandRejectsAmbiguousValuesWithGuidance) {
#ifndef _WIN32
    const auto manifest = root / "ambiguous.json";
    for (const std::string& bad :
         {std::string("src/alpha.cpp:demo::alpha:modify"),
          std::string("src/alpha.cpp:alpha")}) {
        std::string merged;
        const int rc = run_cli_merged(
            lci_bin,
            {"context", "save", "--task", "t", "--ref", bad, "-o",
             manifest.string(), "-r", root.string()},
            merged);
        EXPECT_NE(rc, 0) << bad << "\n" << merged;
        EXPECT_NE(merged.find("--ref-json"), std::string::npos)
            << bad << "\n" << merged;
        EXPECT_FALSE(std::filesystem::exists(manifest)) << bad;
    }
#else
    GTEST_SKIP() << "merged stderr capture is POSIX-only";
#endif
}

// An invalid budget is rejected before any server is contacted.
TEST_F(CliContextTest, LoadRejectsNonPositiveBudget) {
#ifndef _WIN32
    std::string merged;
    const int rc = run_cli_merged(
        lci_bin,
        {"context", "load", "whatever.json", "--max-tokens", "0", "-r",
         root.string()},
        merged);
    EXPECT_NE(rc, 0) << merged;
    EXPECT_NE(merged.find("--max-tokens"), std::string::npos) << merged;
    // The budget is rejected before any server is contacted.
    EXPECT_EQ(merged.find("Index server not running"), std::string::npos)
        << merged;
#else
    std::string out;
    EXPECT_FALSE(subprocess::run_capture(
        context_args("load", {"whatever.json", "--max-tokens", "0", "-r",
                              root.string()}),
        "", out));
#endif
}

// Root confinement: an output path outside the project root is refused and no
// file is created there; a failed save leaves an existing file untouched.
TEST_F(CliContextTest, SaveRefusesEscapingOutputAndPreservesExistingFile) {
#ifndef _WIN32
    const auto outside = std::filesystem::temp_directory_path() /
                         (root.filename().string() + "-outside.json");
    std::error_code ec;
    std::filesystem::remove(outside, ec);

    std::string merged;
    int rc = run_cli_merged(
        lci_bin,
        {"context", "save", "--task", "t", "--ref-json",
         R"({"f":"src/alpha.cpp"})", "-o", outside.string(), "-r",
         root.string()},
        merged);
    EXPECT_NE(rc, 0) << merged;
    EXPECT_NE(merged.find("Error:"), std::string::npos) << merged;
    EXPECT_FALSE(std::filesystem::exists(outside));

    // A failed save (selector-less ref) must not clobber an existing manifest.
    const auto manifest = root / "keep.json";
    {
        std::ofstream f(manifest);
        f << "SENTINEL";
    }
    merged.clear();
    rc = run_cli_merged(
        lci_bin,
        {"context", "save", "--task", "t", "--ref-json", R"({"role":"modify"})",
         "-o", manifest.string(), "-r", root.string()},
        merged);
    EXPECT_NE(rc, 0) << merged;
    EXPECT_EQ(read_file_to_string(manifest), "SENTINEL");
#else
    GTEST_SKIP() << "merged stderr capture is POSIX-only";
#endif
}

// A missing manifest is a nonzero failure with a diagnostic on stderr.
TEST_F(CliContextTest, LoadMissingManifestExitsNonZero) {
#ifndef _WIN32
    std::string merged;
    const int rc = run_cli_merged(
        lci_bin,
        {"context", "load", "does-not-exist.json", "-r", root.string()},
        merged);
    EXPECT_NE(rc, 0) << merged;
    EXPECT_NE(merged.find("Error:"), std::string::npos) << merged;
#else
    std::string out;
    EXPECT_FALSE(subprocess::run_capture(
        context_args("load",
                     {"does-not-exist.json", "-r", root.string()}),
        "", out));
#endif
}

// A load whose refs do not resolve is still a successful structured response:
// exit 0 with an `unresolved` array and matching stats.
TEST_F(CliContextTest, LoadUnresolvedRefsIsSuccessfulStructuredResponse) {
    const auto manifest = root / "unresolved.json";
    std::string out;
    ASSERT_TRUE(subprocess::run_capture(
        context_args("save",
                     {"--task", "t", "--ref-json",
                      R"({"f":"src/nope.cpp","s":"missing_symbol"})", "-o",
                      manifest.string(), "-r", root.string()}),
        "", out))
        << out;

    out.clear();
    ASSERT_TRUE(subprocess::run_capture(
        context_args("load",
                     {manifest.string(), "-r", root.string()}),
        "", out))
        << out;
    auto loaded = nlohmann::json::parse(out);
    ASSERT_TRUE(loaded.contains("unresolved")) << loaded.dump();
    ASSERT_GT(loaded["unresolved"].size(), 0u);
    EXPECT_EQ(loaded["stats"].value("unresolved_count", -1),
              static_cast<int>(loaded["unresolved"].size()));
}

// A daemon that answers for a DIFFERENT root is unavailable for the requested
// one: the command must fail loudly rather than silently use the wrong index.
// The wrong-root guard is exercised deterministically by pointing this root's
// socket at another live server's socket (a symlink), which is exactly what a
// hash collision presents as.
TEST(CliContextDaemonTest, WrongRootDaemonExitsNonZeroWithDiagnostic) {
#ifndef _WIN32
    namespace fs = std::filesystem;
    const auto lci_bin =
        lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root_a = lci::test::unique_temp_dir("lci_ctx_daemon_a_");
    const auto root_b = lci::test::unique_temp_dir("lci_ctx_daemon_b_");
    fs::create_directories(root_a);
    fs::create_directories(root_b);
    ensure_lci_server_indexed(lci_bin, root_a);

    const std::string sock_a =
        lci::get_socket_path_for_root(fs::absolute(root_a).string());
    const std::string sock_b =
        lci::get_socket_path_for_root(fs::absolute(root_b).string());
    std::error_code ec;
    ASSERT_NE(sock_a, sock_b) << "root hashes collided; test setup invalid";
    fs::remove(sock_b, ec);
    fs::create_symlink(sock_a, sock_b, ec);
    ASSERT_FALSE(ec) << ec.message();

    std::string merged;
    const int rc = run_cli_merged(
        lci_bin,
        {"context", "load", "missing.json", "-r", root_b.string()}, merged);
    EXPECT_NE(rc, 0) << merged;
    EXPECT_NE(merged.find("Error:"), std::string::npos) << merged;

    fs::remove(sock_b, ec);
    shutdown_lci_server(lci_bin, root_a);
    fs::remove_all(root_a, ec);
    fs::remove_all(root_b, ec);
#else
    GTEST_SKIP() << "merged stderr capture is POSIX-only";
#endif
}

// -- lci mcp --tools: a session sees and calls only the tools it names -------
// A client that grants a turn three tools still paid for all of them on every
// request: tools/list carried every schema, and the Claude CLI cannot narrow
// MCP tools by allowlist. These drive the built binary down both serving
// paths — in-process (--include forces it) and the bridge to the per-root
// index server — because the filter is applied separately on each.

#ifndef _WIN32
struct McpSession {
    int exit_code{-1};
    std::vector<nlohmann::json> frames;  // stdout, one JSON-RPC frame a line
    std::string stderr_text;
};

class CliMcpToolsTest : public ::testing::Test {
  protected:
    std::filesystem::path lci_bin;
    std::filesystem::path root;
    std::filesystem::path io_dir;  // stdin/stderr files, outside the root

    void SetUp() override {
        lci_bin = lci::test::lci_binary_path();
        ASSERT_TRUE(std::filesystem::exists(lci_bin)) << lci_bin;
        root = lci::test::unique_temp_dir("lci_mcp_tools_");
        io_dir = lci::test::unique_temp_dir("lci_mcp_tools_io_");
        std::filesystem::create_directories(io_dir);
        write_corpus_file(root, "a.cpp",
                          "int alpha() { return 1; }\n"
                          "int beta() { return alpha(); }\n");
    }

    void TearDown() override {
        shutdown_lci_server(lci_bin, root);
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::filesystem::remove_all(io_dir, ec);
    }

    std::vector<std::string> in_process_args(const std::string& tools) const {
        return {"mcp", "--tools", tools, "--include", "*.cpp", "-r",
                root.string()};
    }

    std::vector<std::string> bridge_args(const std::string& tools) const {
        return {"mcp", "--tools", tools, "-r", root.string()};
    }

    // Pipes `requests` to `lci <args>` and collects its stdout frames, stderr
    // and exit code. XDG_CONFIG_HOME points away from this host's user config,
    // whose error_report "capture" default would add stderr and files.
    McpSession run_session(const std::vector<std::string>& args,
                           const std::vector<nlohmann::json>& requests) {
        const auto stdin_path = io_dir / "stdin.jsonl";
        const auto stderr_path = io_dir / "stderr.txt";
        {
            std::ofstream in(stdin_path);
            for (const auto& r : requests) in << r.dump() << '\n';
        }
        std::string command =
            "XDG_CONFIG_HOME=/nonexistent/lci-test-xdg " +
            shell_quote(lci_bin.string());
        for (const auto& a : args) command += " " + shell_quote(a);
        command += " < " + shell_quote(stdin_path.string()) + " 2> " +
                   shell_quote(stderr_path.string());

        McpSession session;
        FILE* pipe = ::popen(command.c_str(), "r");
        if (!pipe) return session;
        std::string out;
        std::array<char, 4096> buffer{};
        size_t n = 0;
        while ((n = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
            out.append(buffer.data(), n);
        }
        const int status = ::pclose(pipe);
        if (status != -1 && WIFEXITED(status)) {
            session.exit_code = WEXITSTATUS(status);
        }
        std::istringstream lines(out);
        for (std::string line; std::getline(lines, line);) {
            if (!line.empty()) {
                session.frames.push_back(nlohmann::json::parse(line));
            }
        }
        std::ifstream err(stderr_path);
        session.stderr_text.assign(std::istreambuf_iterator<char>(err), {});
        // A bridge session whose server cannot start falls back to an
        // in-process index with only a stderr warning, so the *OverTheBridge
        // tests would pass on the in-process path. No session here may take
        // that fallback.
        EXPECT_EQ(session.stderr_text.find("falling back"), std::string::npos)
            << session.stderr_text;
        return session;
    }
};

nlohmann::json mcp_request(int id, const std::string& method,
                           nlohmann::json params = nlohmann::json::object()) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"method", method},
            {"params", std::move(params)}};
}

// initialize, tools/list (id 2), a call outside the allowlist (id 3) and a
// call inside it (id 4).
std::vector<nlohmann::json> narrowing_requests() {
    return {
        mcp_request(1, "initialize", {{"protocolVersion", "2025-06-18"}}),
        {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}},
        mcp_request(2, "tools/list"),
        mcp_request(3, "tools/call",
                    {{"name", "browse_file"},
                     {"arguments", nlohmann::json::object()}}),
        mcp_request(4, "tools/call",
                    {{"name", "info"}, {"arguments", nlohmann::json::object()}}),
    };
}

// Tool calls answer from a worker thread, so frames are matched by id.
std::map<int, nlohmann::json> frames_by_id(const McpSession& session) {
    std::map<int, nlohmann::json> by_id;
    for (const auto& f : session.frames) {
        if (f.contains("id") && f["id"].is_number_integer()) {
            by_id[f["id"].get<int>()] = f;
        }
    }
    return by_id;
}

void expect_session_serves_only_info_and_search(const McpSession& session) {
    ASSERT_EQ(session.exit_code, 0) << session.stderr_text;
    auto by_id = frames_by_id(session);

    ASSERT_TRUE(by_id.count(2)) << session.stderr_text;
    std::vector<std::string> listed;
    for (const auto& t : by_id[2]["result"]["tools"]) {
        listed.push_back(t["name"].get<std::string>());
        EXPECT_TRUE(t.contains("inputSchema")) << t.dump();
    }
    EXPECT_EQ(listed, (std::vector<std::string>{"info", "search"}));

    ASSERT_TRUE(by_id.count(3)) << session.stderr_text;
    ASSERT_TRUE(by_id[3].contains("error")) << by_id[3].dump();
    EXPECT_EQ(by_id[3]["error"]["code"].get<int>(), -32602);
    const auto message = by_id[3]["error"]["message"].get<std::string>();
    EXPECT_NE(message.find("browse_file"), std::string::npos) << message;
    EXPECT_NE(message.find("--tools"), std::string::npos) << message;

    ASSERT_TRUE(by_id.count(4)) << session.stderr_text;
    ASSERT_TRUE(by_id[4].contains("result")) << by_id[4].dump();
    EXPECT_FALSE(by_id[4]["result"].value("isError", false));
}

void expect_unknown_tool_refused_at_startup(const McpSession& session) {
    EXPECT_NE(session.exit_code, 0);
    EXPECT_TRUE(session.frames.empty()) << "a refused --tools must not serve";
    // Names the offender and lists what does exist, so the caller can fix it.
    EXPECT_NE(session.stderr_text.find("nope"), std::string::npos)
        << session.stderr_text;
    EXPECT_NE(session.stderr_text.find("callers"), std::string::npos)
        << session.stderr_text;
}

TEST_F(CliMcpToolsTest, NarrowsListAndCallsInProcess) {
    expect_session_serves_only_info_and_search(
        run_session(in_process_args(" search , info "), narrowing_requests()));
}

TEST_F(CliMcpToolsTest, NarrowsListAndCallsOverTheBridge) {
    expect_session_serves_only_info_and_search(
        run_session(bridge_args("search,info"), narrowing_requests()));
}

TEST_F(CliMcpToolsTest, UnknownToolNameFailsAtStartupInProcess) {
    expect_unknown_tool_refused_at_startup(
        run_session(in_process_args("search,nope"), narrowing_requests()));
}

TEST_F(CliMcpToolsTest, UnknownToolNameFailsAtStartupOverTheBridge) {
    expect_unknown_tool_refused_at_startup(
        run_session(bridge_args("search,nope"), narrowing_requests()));
}

// The MCP handshake must never wait on the corpus: a client gives up on a
// server whose `initialize` outlives its connect deadline. The in-process path
// already answers it before indexing; the default bridge path waited for the
// spawned server's whole index build first, and then held every frame behind
// a tool call that was itself waiting on the index, liveness pings included. LCI_DEBUG_INDEX_DELAY_MS holds the
// spawned server's build back, so the window is wide and deterministic; the
// tool call that follows must still wait the index out and answer from it.
TEST_F(CliMcpToolsTest, BridgeAnswersInitializeBeforeTheIndexIsReady) {
    constexpr int kIndexDelayMs = 6000;
    const auto stdin_path = io_dir / "stdin_handshake.jsonl";
    const auto stderr_path = io_dir / "stderr_handshake.txt";
    {
        std::ofstream in(stdin_path);
        in << mcp_request(1, "initialize", {{"protocolVersion", "2025-06-18"}})
                  .dump()
           << '\n';
        in << mcp_request(2, "tools/call",
                          {{"name", "search"},
                           {"arguments", {{"pattern", "alpha"}}}})
                  .dump()
           << '\n';
        // A liveness ping sent while the tool call still waits on the index.
        in << mcp_request(3, "ping", nlohmann::json::object()).dump() << '\n';
    }
    const std::string command =
        "XDG_CONFIG_HOME=/nonexistent/lci-test-xdg LCI_DEBUG_INDEX_DELAY_MS=" +
        std::to_string(kIndexDelayMs) + " " + shell_quote(lci_bin.string()) +
        " mcp -r " + shell_quote(root.string()) + " < " +
        shell_quote(stdin_path.string()) + " 2> " +
        shell_quote(stderr_path.string());

    const auto started = std::chrono::steady_clock::now();
    FILE* pipe = ::popen(command.c_str(), "r");
    ASSERT_NE(pipe, nullptr);
    std::map<int, nlohmann::json> by_id;
    std::map<int, long long> answered_ms;
    std::array<char, 1 << 16> line{};
    while (std::fgets(line.data(), static_cast<int>(line.size()), pipe)) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started)
                            .count();
        auto frame = nlohmann::json::parse(line.data(), nullptr, false);
        if (frame.is_object() && frame.contains("id") &&
            frame["id"].is_number_integer()) {
            by_id[frame["id"].get<int>()] = frame;
            answered_ms[frame["id"].get<int>()] = ms;
        }
    }
    ::pclose(pipe);
    std::ifstream err(stderr_path);
    const std::string stderr_text{std::istreambuf_iterator<char>(err), {}};
    ASSERT_EQ(stderr_text.find("falling back"), std::string::npos)
        << stderr_text;

    ASSERT_TRUE(by_id.count(1)) << stderr_text;
    EXPECT_TRUE(by_id[1].contains("result")) << by_id[1].dump();
    EXPECT_LT(answered_ms[1], kIndexDelayMs - 2000)
        << "initialize waited for the index build; stderr: " << stderr_text;

    ASSERT_TRUE(by_id.count(2)) << stderr_text;
    ASSERT_TRUE(by_id[2].contains("result")) << by_id[2].dump();
    EXPECT_FALSE(by_id[2]["result"].value("isError", false))
        << by_id[2].dump();
    EXPECT_NE(by_id[2].dump().find("alpha"), std::string::npos)
        << "the tool call must answer from the finished index: "
        << by_id[2].dump();

    ASSERT_TRUE(by_id.count(3)) << stderr_text;
    EXPECT_TRUE(by_id[3].contains("result")) << by_id[3].dump();
    EXPECT_LT(answered_ms[3], kIndexDelayMs - 2000)
        << "the ping queued behind a tool call waiting on the index";
}

// An empty allowlist would serve nothing; "every tool" is spelled by leaving
// --tools out. Both an empty value and an empty name inside a list refuse.
TEST_F(CliMcpToolsTest, EmptyToolsValueOrNameIsRefused) {
    for (const std::string spec : {"", " ", "search,,info", "search,"}) {
        auto session = run_session(in_process_args(spec), narrowing_requests());
        EXPECT_NE(session.exit_code, 0) << "spec '" << spec << "'";
        EXPECT_TRUE(session.frames.empty()) << "spec '" << spec << "'";
        EXPECT_NE(session.stderr_text.find("--tools"), std::string::npos)
            << "spec '" << spec << "': " << session.stderr_text;
    }
}

// `info` describes the session, not the binary: its overview lists only the
// served tools, and help for a tool the session does not serve answers the
// same unknown-tool error a call to it would.
std::vector<nlohmann::json> info_requests() {
    auto info_call = [](int id, nlohmann::json arguments) {
        return mcp_request(id, "tools/call",
                           {{"name", "info"}, {"arguments", std::move(arguments)}});
    };
    return {
        mcp_request(1, "initialize", {{"protocolVersion", "2025-06-18"}}),
        {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}},
        info_call(2, nlohmann::json::object()),
        info_call(3, {{"tool", "browse_file"}}),
        info_call(4, {{"tool", "files"}}),  // historic alias of find_files
        info_call(5, {{"tool", "search"}}),
        info_call(6, {{"tool", "version"}}),
    };
}

void expect_info_describes_only_info_and_search(const McpSession& session) {
    ASSERT_EQ(session.exit_code, 0) << session.stderr_text;
    auto by_id = frames_by_id(session);

    ASSERT_TRUE(by_id.count(2)) << session.stderr_text;
    ASSERT_TRUE(by_id[2].contains("result")) << by_id[2].dump();
    auto overview = nlohmann::json::parse(
        by_id[2]["result"]["content"][0]["text"].get<std::string>());
    std::vector<std::string> listed;
    for (const auto& entry : overview["available_tools"]) {
        const auto text = entry.get<std::string>();
        listed.push_back(text.substr(0, text.find(' ')));
    }
    EXPECT_EQ(listed, (std::vector<std::string>{"search", "info"}))
        << overview.dump();

    for (int refused : {3, 4}) {
        ASSERT_TRUE(by_id.count(refused)) << session.stderr_text;
        ASSERT_TRUE(by_id[refused].contains("error")) << by_id[refused].dump();
        EXPECT_EQ(by_id[refused]["error"]["code"].get<int>(), -32602);
        EXPECT_NE(by_id[refused]["error"]["message"].get<std::string>().find(
                      "--tools"),
                  std::string::npos)
            << by_id[refused].dump();
    }

    for (int served : {5, 6}) {
        ASSERT_TRUE(by_id.count(served)) << session.stderr_text;
        ASSERT_TRUE(by_id[served].contains("result")) << by_id[served].dump();
        EXPECT_FALSE(by_id[served]["result"].value("isError", false));
    }
}

TEST_F(CliMcpToolsTest, InfoDescribesOnlyServedToolsInProcess) {
    expect_info_describes_only_info_and_search(
        run_session(in_process_args("search,info"), info_requests()));
}

TEST_F(CliMcpToolsTest, InfoDescribesOnlyServedToolsOverTheBridge) {
    expect_info_describes_only_info_and_search(
        run_session(bridge_args("search,info"), info_requests()));
}

TEST_F(CliMcpToolsTest, WithoutToolsFlagEveryToolIsServed) {
    auto session = run_session(
        {"mcp", "--include", "*.cpp", "-r", root.string()},
        {mcp_request(2, "tools/list")});
    ASSERT_EQ(session.exit_code, 0) << session.stderr_text;
    auto by_id = frames_by_id(session);
    ASSERT_TRUE(by_id.count(2)) << session.stderr_text;
    std::set<std::string> listed;
    for (const auto& t : by_id[2]["result"]["tools"]) {
        listed.insert(t["name"].get<std::string>());
    }
    EXPECT_TRUE(listed.count("browse_file"));
    EXPECT_TRUE(listed.count("callers"));
    EXPECT_TRUE(listed.count("search"));
}

// One query, one answer: each run below is a program of its own, because
// abseil's hash seed is an address and a forked child keeps its parent's. The
// corpus is made of ties. Many functions sit on one line, one API reaches
// several sinks at the same depth, and the files lose uneven parts of their
// score, so the order of adding shows in the last digits.
class CliMcpDeterminismTest : public CliMcpToolsTest {
  protected:
    static constexpr int kRuns = 6;

    void SetUp() override {
        CliMcpToolsTest::SetUp();
        // The error report is off unless the project asks for it.
        write_corpus_file(root, ".lci.kdl",
                          "insight {\n    error_report \"on\"\n}\n");
        for (int i = 0; i < 40; ++i) {
            const std::string n = std::to_string(i);
            std::string src;
            // Uneven deductions: one to five swallows in a function, and a
            // different number of clean functions beside it.
            src += "export function uneven" + n + "(f) {\n";
            for (int k = 0; k <= i % 5; ++k) {
                src += "  try { f(" + std::to_string(k) +
                       "); } catch (e) {}\n";
            }
            src += "}\n";
            for (int k = 0; k < i % 7; ++k) {
                src += "function clean" + n + "_" + std::to_string(k) +
                       "(a) { return a + 1; }\n";
            }
            // Eight arms on one line. Each is a write that can stay half
            // done, and the finding counts the changes of the arm it names.
            src += "function arms" + n + "(x) { try { switch (x) {";
            for (int k = 0; k < 8; ++k) {
                src += " case " + std::to_string(k) + ": updateInventory();";
                for (int w = 0; w <= k; ++w) src += " saveOrder();";
                src += " break;";
            }
            src += " } } catch (e) { throw e; } }\n";
            // Ties on one line: swallows, unreleased handles, pure functions.
            for (const char* t : {"d", "a", "c", "b"}) {
                src += "function sink_" + n + t +
                       "(f) { try { f(); } catch (e) {} } ";
            }
            src += "\n";
            for (const char* t : {"d", "a", "c", "b"}) {
                src += "function leak_" + n + t +
                       "(p) { const h = openHandle(p); h.use(); } ";
            }
            src += "\n";
            for (const char* t : {"d", "a", "c", "b"}) {
                src += "function pure_" + n + t + "(a) { return a + 1; } ";
            }
            src += "\n";
            write_corpus_file(root,
                              "pkg" + std::to_string(i % 6) + "/m" + n + ".js",
                              src);
        }
        // Each API reaches a sink in many files, all at depth 1.
        std::string api;
        for (const char* t : {"One", "Two", "Three", "Four"}) {
            api += std::string("export function api") + t + "(f) {\n";
            for (int i = 0; i < 40; ++i) {
                api += "  sink_" + std::to_string(i) + "a(f);\n";
            }
            api += "}\n";
        }
        write_corpus_file(root, "api/index.js", api);
    }

    // The answer's text in each run; `expected` proves that the query reached
    // the part of the report that the test is about.
    void expect_one_answer(const std::string& tool, nlohmann::json arguments,
                           const std::string& expected) {
        std::string first;
        for (int run = 0; run < kRuns; ++run) {
            auto session = run_session(
                {"mcp", "--include", "*.js", "-r", root.string()},
                {mcp_request(1, "tools/call",
                             {{"name", tool}, {"arguments", arguments}})});
            ASSERT_EQ(session.exit_code, 0) << session.stderr_text;
            auto by_id = frames_by_id(session);
            ASSERT_TRUE(by_id.count(1)) << session.stderr_text;
            ASSERT_TRUE(by_id[1].contains("result")) << by_id[1].dump();
            const auto text =
                by_id[1]["result"]["content"][0]["text"].get<std::string>();
            ASSERT_NE(text.find(expected), std::string::npos) << text;
            if (run == 0) {
                first = text;
                continue;
            }
            ASSERT_EQ(text, first) << tool << " " << arguments.dump()
                                   << ": run " << run << " differs";
        }
    }
};

TEST_F(CliMcpDeterminismTest, SideEffectsSummaryScores) {
    expect_one_answer("side_effects", {{"mode", "summary"}}, "\"score\"");
}

TEST_F(CliMcpDeterminismTest, PureFunctionsOnOneLine) {
    expect_one_answer("side_effects",
                      {{"mode", "pure"}, {"max_results", 1000}}, "pure_0a");
}

TEST_F(CliMcpDeterminismTest, ResourceFindingsOnOneLine) {
    expect_one_answer("code_insight",
                      {{"mode", "detailed"},
                       {"analysis", "resources"},
                       {"attributes", "all"},
                       {"max_results", 500}},
                      "leak_0a");
}

TEST_F(CliMcpDeterminismTest, ErrorFindingsAndExposure) {
    expect_one_answer("code_insight",
                      {{"mode", "detailed"},
                       {"analysis", "errors"},
                       {"max_results", 500}},
                      "api-reaches-swallow");
}

TEST_F(CliMcpDeterminismTest, HalfDoneWritesInArmsOnOneLine) {
    expect_one_answer("side_effects",
                      {{"mode", "impure"}, {"max_results", 1000}},
                      "state changes");
}

TEST_F(CliMcpDeterminismTest, Overview) {
    expect_one_answer("code_insight", {{"mode", "overview"}},
                      "api-reaches-swallow");
}

TEST_F(CliMcpDeterminismTest, Unified) {
    expect_one_answer("code_insight", {{"mode", "unified"}},
                      "api-reaches-swallow");
}

// An --include/--exclude regex that does not compile used to print a
// warning and return every row unfiltered with exit 0: a script asking for
// "only src/" got the whole repo and no failure to notice.
TEST(CliPathFilterTest, InvalidPathRegexFailsTheCommand) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_bad_path_re_");
    fs::create_directories(root);
    write_corpus_file(root, "src/alpha.cpp", "int needle_here = 1;\n");

    struct Case {
        std::vector<std::string> args;
        std::string flag;
    };
    const std::vector<Case> cases = {
        {{"search", "needle_here", "--include", "(", "-r", root.string()},
         "--include"},
        {{"search", "needle_here", "--exclude", "(", "-r", root.string()},
         "--exclude"},
        {{"grep", "needle_here", "--exclude", "(", "-r", root.string()},
         "--exclude"},
    };
    for (const auto& c : cases) {
        std::string out;
        const int code = run_cli_merged(lci_bin, c.args, out);
        EXPECT_NE(code, 0) << c.args[0] << " " << c.flag << "\n" << out;
        EXPECT_NE(out.find("invalid " + c.flag + " regex"), std::string::npos)
            << out;
        EXPECT_EQ(out.find("src/alpha.cpp"), std::string::npos)
            << "no unfiltered rows\n" << out;
    }

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// A command can spell the root otherwise than the server that runs for it, and
// the project can lie in a folder named "tests". Neither makes its files tests.
TEST(CliGrepExcludeTests, TheSpellingOfTheRootDoesNotMatter) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto top = lci::test::unique_temp_dir("lci_grep_root_");
    const auto root = top / "tests" / "app";
    fs::create_directories(root);
    write_corpus_file(root, "src/Worktrees.cs", "class PruneNeedle {}\n");
    write_corpus_file(root, "checks/WorktreesTests.cs",
                      "class PruneNeedleTests {}\n");

    const std::string plain = root.string();
    const std::string dotted = (root / ".").string();
    for (const auto& [first, second] :
         {std::pair{plain, dotted}, std::pair{dotted, plain}}) {
        std::string out;
        // Starts the server under the first spelling.
        EXPECT_EQ(run_cli_merged(lci_bin, {"grep", "PruneNeedle", "-r", first},
                                 out), 0) << out;
        EXPECT_NE(out.find("WorktreesTests.cs"), std::string::npos) << out;
        for (const auto& spelling : {first, second}) {
            EXPECT_EQ(run_cli_merged(lci_bin,
                                     {"grep", "PruneNeedle", "--exclude-tests",
                                      "-r", spelling},
                                     out), 0) << out;
            EXPECT_NE(out.find("Worktrees.cs"), std::string::npos)
                << spelling << "\n" << out;
            EXPECT_EQ(out.find("WorktreesTests.cs"), std::string::npos)
                << spelling << "\n" << out;
            // The regex has no text to look up: the command scans the files
            // itself, and its rows have its own spelling of the root.
            for (const std::vector<std::string>& pattern :
                 {std::vector<std::string>{"PruneNeedle"},
                  {"-E", "[P]\\w+"}}) {
                std::vector<std::string> args = {"search"};
                args.insert(args.end(), pattern.begin(), pattern.end());
                args.insert(args.end(), {"--rank-by", "file-type", "--json",
                                         "-r", spelling});
                EXPECT_EQ(run_cli_merged(lci_bin, args, out), 0) << out;
                EXPECT_NE(out.find("\"score\": 50.0"), std::string::npos)
                    << pattern.back() << " " << spelling << "\n" << out;
            }
        }
        shutdown_lci_server(lci_bin, root);
    }
    std::error_code ec;
    fs::remove_all(top, ec);
}

// `lci grep` asked the server for -n rows (500 without it) and only then
// filtered and counted them: wrong counts, missing files, false "0 matches".
TEST(CliGrepLimitTest, FiltersAndCountsSeeEveryMatch) {
    namespace fs = std::filesystem;
    const auto lci_bin = lci::test::lci_binary_path();
    ASSERT_TRUE(fs::exists(lci_bin)) << lci_bin;
    const auto root = lci::test::unique_temp_dir("lci_grep_limit_");
    fs::create_directories(root);
    std::string many;
    for (int i = 0; i < 700; ++i) {
        many += "int needle_here_" + std::to_string(i) + " = 1;\n";
    }
    write_corpus_file(root, "big_test.cpp", many);
    write_corpus_file(root, "other_test.cpp", many);
    write_corpus_file(root, "alpha.cpp", "int needle_here_alpha = 1;\n");
    write_corpus_file(root, "beta.cpp",
                      "int beta_token = 1;\n// a comment\nint kept_line = 2;\n"
                      "int other_line = 3;\n");

    auto grep = [&](std::vector<std::string> flags) {
        std::vector<std::string> args = {"grep", "needle_here"};
        args.insert(args.end(), flags.begin(), flags.end());
        args.insert(args.end(), {"-r", root.string()});
        std::string out;
        EXPECT_EQ(run_cli_merged(lci_bin, args, out), 0) << out;
        return out;
    };
    auto has = [](const std::string& out, const std::string& text) {
        return out.find(text) != std::string::npos;
    };

    std::string out = grep({"-c"});
    EXPECT_TRUE(has(out, "big_test.cpp: 700")) << out;
    EXPECT_TRUE(has(out, "other_test.cpp: 700")) << out;
    EXPECT_TRUE(has(out, "alpha.cpp: 1")) << out;

    out = grep({"-l", "-n", "2"});
    EXPECT_TRUE(has(out, "only the first 2 files are shown")) << out;

    // The filters leave one match, wherever it stands among all of them.
    for (const std::vector<std::string>& flags :
         {std::vector<std::string>{"--exclude-tests", "-n", "1"},
          {"--exclude", "_test", "-n", "1"},
          {"-M", "1", "-l", "-n", "0"}}) {
        out = grep(flags);
        EXPECT_TRUE(has(out, "alpha.cpp")) << out;
        EXPECT_FALSE(has(out, "there are more")) << out;
    }

    // Nor does a row the filter drops use up the limit: this one comes first.
    out = grep({"--exclude", "alpha", "-n", "1"});
    EXPECT_TRUE(has(out, "Found 1 matches")) << out;
    EXPECT_TRUE(has(out, "_test.cpp")) << out;

    // A cut list says so.
    out = grep({"-n", "5"});
    EXPECT_TRUE(has(out, "Found 5 matches")) << out;
    EXPECT_TRUE(has(out, "there are more")) << out;
    out = grep({"-n", "5", "--json"});
    EXPECT_TRUE(has(out, "\"truncated\": true")) << out;
    out = grep({"-n", "1401"});
    EXPECT_TRUE(has(out, "Found 1401 matches")) << out;
    EXPECT_FALSE(has(out, "there are more")) << out;
    out = grep({"-n", "0"});
    EXPECT_TRUE(has(out, "Found 1401 matches")) << out;

    // Inverted, a line is out when the expression matches it.
    EXPECT_EQ(run_cli_merged(lci_bin,
                             {"grep", "needle_here_[1-9]", "-E", "-v", "-n",
                              "0", "-r", root.string()},
                             out),
              0)
        << out;
    EXPECT_TRUE(has(out, "needle_here_0 ")) << out;
    EXPECT_FALSE(has(out, "needle_here_1 ")) << out;

    // A comment does not use up the share of its file.
    EXPECT_EQ(run_cli_merged(lci_bin,
                             {"grep", "beta_token", "-v", "--exclude-comments",
                              "-M", "1", "-r", root.string()},
                             out),
              0)
        << out;
    EXPECT_TRUE(has(out, "kept_line")) << out;
    EXPECT_FALSE(has(out, "other_line")) << out;

    EXPECT_EQ(run_cli_merged(lci_bin,
                             {"grep", "needle_here_1 =", "-v", "-n", "1", "-r",
                              root.string()},
                             out),
              0)
        << out;
    EXPECT_TRUE(has(out, "Found 1 matches")) << out;
    EXPECT_TRUE(has(out, "only the first 1 lines are shown")) << out;

    shutdown_lci_server(lci_bin, root);
    std::error_code ec;
    fs::remove_all(root, ec);
}
#endif  // _WIN32

TEST(GrepFiltersApplyPathFilters, InvalidRegexThrowsInsteadOfPassingAll) {
    nlohmann::json rows = nlohmann::json::array();
    rows.push_back({{"path", "src/a.cpp"}, {"line", 1}});
    EXPECT_THROW(gf::apply_path_filters(rows, "", "("), std::invalid_argument);
    EXPECT_THROW(gf::apply_path_filters(rows, "(", ""), std::invalid_argument);
    EXPECT_EQ(gf::apply_path_filters(rows, "", "^src/").size(), 1u);
}

#ifndef _WIN32
// -- A server that is still indexing (models/README.md F4, F5, F6) -----------
//
// `lci server --daemon` with LCI_DEBUG_INDEX_DELAY_MS holds the startup build
// back, so each test meets a listening server whose index is not ready.

class CliIndexingServerTest : public ::testing::Test {
  protected:
    std::filesystem::path lci_bin;
    std::filesystem::path root;

    void SetUp() override {
        lci_bin = lci::test::lci_binary_path();
        ASSERT_TRUE(std::filesystem::exists(lci_bin)) << lci_bin;
        root = lci::test::unique_temp_dir("lci_cli_indexing_");
        std::filesystem::create_directories(root);
        write_corpus_file(root, "a.go",
                          "package a\n\nfunc HelloIndexing() {}\n");
    }

    void TearDown() override {
        ::unsetenv("LCI_DEBUG_INDEX_DELAY_MS");
        shutdown_lci_server(lci_bin, root);
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    // Starts a daemon whose index build is held back by `delay_ms`, and
    // waits until its socket answers.
    void start_delayed_daemon(int delay_ms) {
        ::setenv("LCI_DEBUG_INDEX_DELAY_MS", std::to_string(delay_ms).c_str(), 1);
        std::string out;
        ASSERT_EQ(run_cli_merged(lci_bin,
                                 {"server", "--daemon", "-r", root.string()},
                                 out),
                  0)
            << out;
        ::unsetenv("LCI_DEBUG_INDEX_DELAY_MS");
        Client client(get_socket_path_for_root(root.string()));
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!client.is_server_running() &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        ASSERT_TRUE(client.is_server_running());
    }
};

// F4: `lci status` asked /stats first, which answers 503 while the index
// builds, and exited 1 instead of reporting the indexing server.
TEST_F(CliIndexingServerTest, StatusReportsAServerThatIsStillIndexing) {
    start_delayed_daemon(8000);
    std::string out;
    ASSERT_EQ(run_cli_merged(lci_bin, {"status", "--json", "-r", root.string()},
                             out),
              0)
        << out;
    const auto report = nlohmann::json::parse(out);
    EXPECT_EQ(report.value("ready", true), false) << out;
    EXPECT_EQ(report.value("status", ""), "indexing") << out;
    // The endpoint is known before the index is (docs/INTEGRATION.md).
    EXPECT_EQ(report.value("running", false), true) << out;
    EXPECT_EQ(report.value("address", ""),
              get_socket_path_for_root(root.string()))
        << out;
}

// F9: `lci shutdown` said "shut down" when the server had given its address
// back, while its process still ran. The real command and process; on an idle
// machine the fault passes here too, so IndexHostTest.LastOneIsNotGoneBefore-
// ItsProcessIs is the test that decides.
TEST_F(CliIndexingServerTest, ShutdownReturnsWhenTheProcessIsGone) {
#ifndef __linux__
    GTEST_SKIP() << "needs /proc to tell an exited process from a running one";
#endif
    start_delayed_daemon(8000);
    const auto server = registered_instance(
        instance_registry_dir(), get_socket_path_for_root(root.string()));
    ASSERT_NE(server.pid, 0u);
    const auto command_line = [&] {
        std::ifstream in("/proc/" + std::to_string(server.pid) + "/cmdline");
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    ASSERT_NE(command_line(), "");

    std::string out;
    ASSERT_EQ(run_cli_merged(lci_bin, {"shutdown", "-r", root.string()}, out),
              0)
        << out;
    // Empty once it has exited, also while nobody has reaped it yet.
    EXPECT_EQ(command_line(), "") << out;
}

// F6: a query that found the server still indexing failed with 503; only a
// query that started the server waited for its index.
TEST_F(CliIndexingServerTest, QueryWaitsForAServerThatIsStillIndexing) {
    start_delayed_daemon(3000);
    std::string out;
    ASSERT_EQ(run_cli_merged(lci_bin,
                             {"search", "HelloIndexing", "-r", root.string()},
                             out),
              0)
        << out;
    EXPECT_NE(out.find("HelloIndexing"), std::string::npos) << out;
}

// F5: a second `lci server --daemon` for a served root printed "starting"
// and exited 0, and its failed start removed the live server's socket.
TEST_F(CliIndexingServerTest, SecondServerForAServedRootIsRefused) {
    start_delayed_daemon(0);
    std::string out;
    EXPECT_NE(run_cli_merged(lci_bin,
                             {"server", "--daemon", "-r", root.string()}, out),
              0)
        << out;
    EXPECT_NE(out.find("already serving"), std::string::npos) << out;

    // The live server is still reachable at its socket.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    Client client(get_socket_path_for_root(root.string()));
    EXPECT_TRUE(client.is_server_running());
    EXPECT_TRUE(std::filesystem::exists(get_socket_path_for_root(root.string())));
}
#endif  // _WIN32

}  // namespace
}  // namespace cli
}  // namespace lci
