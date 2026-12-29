#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/indexing/pipeline_scanner.h>

#include "unique_temp.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "portable_env.h"

#ifndef _WIN32
#include <unistd.h>
#endif

namespace lci {
namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Default config
// ---------------------------------------------------------------------------
TEST(DefaultConfigTest, HasExpectedDefaults) {
    auto cfg = make_default_config();

    EXPECT_EQ(cfg.version, 1);
    EXPECT_FALSE(cfg.project.root.empty());

    EXPECT_EQ(cfg.index.max_file_size, 10 * 1024 * 1024);
    EXPECT_EQ(cfg.index.max_total_size_mb, 500);
    EXPECT_EQ(cfg.index.max_file_count, 50000);
    EXPECT_FALSE(cfg.index.follow_symlinks);
    EXPECT_TRUE(cfg.index.respect_gitignore);
    EXPECT_TRUE(cfg.index.watch_mode);
    EXPECT_EQ(cfg.index.watch_debounce_ms, 300);

    EXPECT_EQ(cfg.performance.max_memory_mb, 500);
    EXPECT_EQ(cfg.performance.indexing_timeout_sec, 120);

    EXPECT_NE(std::find(cfg.naming.component_function_extensions.begin(),
                        cfg.naming.component_function_extensions.end(), ".tsx"),
              cfg.naming.component_function_extensions.end());
    EXPECT_NE(std::find(cfg.naming.component_function_extensions.begin(),
                        cfg.naming.component_function_extensions.end(), ".svelte"),
              cfg.naming.component_function_extensions.end());
    EXPECT_EQ(std::find(cfg.naming.component_function_extensions.begin(),
                        cfg.naming.component_function_extensions.end(), ".ts"),
              cfg.naming.component_function_extensions.end());
}

// ---------------------------------------------------------------------------
// Default exclusion patterns
// ---------------------------------------------------------------------------
TEST(DefaultConfigTest, HasExclusionPatterns) {
    auto cfg = make_default_config();
    EXPECT_FALSE(cfg.exclude.empty());

    auto has = [&](const std::string& pattern) {
        return std::find(cfg.exclude.begin(), cfg.exclude.end(), pattern) !=
               cfg.exclude.end();
    };
    EXPECT_TRUE(has("**/.git/**"));
    EXPECT_TRUE(has("**/node_modules/**"));
    EXPECT_TRUE(has("**/dist/**"));
}

// ---------------------------------------------------------------------------
// Default-exclude contract: pin the exact pattern list to match Go binary.
// Any drift here is a parity-defeating divergence — file a fix or update
// both sides together.
// ---------------------------------------------------------------------------

TEST(DefaultExcludeContract, LocksPatternCount) {
    auto cfg = make_default_config();
    // Historical note: the Go binary shipped 124 patterns. The C++ default
    // deliberately diverges: test files/dirs, fixtures, ui/ and public/ are
    // first-party content and are INDEXED (grep-parity mandate; filtering
    // tests is a query-time flag, not an index-time hole). Locking the
    // count here catches accidental drops or duplicates.
    // 82 -> 98 (2026-08-04): generated-artifact classes — compiled/,
    // coverage/, __generated__/, *.generated.*, *.map, and ten lockfile
    // names (see the OOM incident that motivated them).
    // 98 -> 100 (2026-08-11): hyphenated build-dir conventions
    // (**/build-*/**, **/cmake-build-*/**) — build-errlookup indexed
    // 1.2 GB of its own _deps before these.
    EXPECT_EQ(cfg.exclude.size(), 100u);
}

TEST(DefaultExcludeContract, IncludesAllVcsAndDotfileDirs) {
    auto cfg = make_default_config();
    auto has = [&](const std::string& p) {
        return std::find(cfg.exclude.begin(), cfg.exclude.end(), p) !=
               cfg.exclude.end();
    };
    EXPECT_TRUE(has("**/.git/**"));
    EXPECT_TRUE(has("**/.*/**"));
}

TEST(DefaultExcludeContract, IncludesAllBuildAndDepDirs) {
    auto cfg = make_default_config();
    auto has = [&](const std::string& p) {
        return std::find(cfg.exclude.begin(), cfg.exclude.end(), p) !=
               cfg.exclude.end();
    };
    for (const auto* p : {"**/node_modules/**", "**/vendor/**",
                           "**/bower_components/**", "**/jspm_packages/**",
                           "**/dist/**", "**/build/**", "**/out/**",
                           "**/target/**", "**/bin/**", "**/obj/**"}) {
        EXPECT_TRUE(has(p)) << "missing build/dep exclude: " << p;
    }
    // ui/ and public/ are first-party source in web projects and must be
    // indexed (pocketbase ui/src was invisible to search under the old
    // blanket excludes). Generated bundles inside them are still dropped
    // by the *.min.js / *.bundle.js rules.
    EXPECT_FALSE(has("**/ui/**"));
    EXPECT_FALSE(has("**/public/**"));
}

TEST(DefaultExcludeContract, TestPatternsAreNotExcluded) {
    // Test files and test/fixture directories are first-party code. Grep
    // finds them; search must too. Filtering tests is a query-time flag
    // (search flags=nt), never an index-time exclusion — the old excludes
    // made every *_test.go identifier a false-empty search result.
    auto cfg = make_default_config();
    auto has = [&](const std::string& p) {
        return std::find(cfg.exclude.begin(), cfg.exclude.end(), p) !=
               cfg.exclude.end();
    };
    for (const auto* p : {"**/*_test.go", "**/test_*.py", "**/*.test.ts",
                           "**/*.spec.js", "**/*_spec.rb", "**/*Test.java",
                           "**/*Test.kt", "**/*Test.php", "**/test_*",
                           "**/__tests__/**", "**/test/**", "**/tests/**",
                           "**/testdata/**", "**/fixtures/**"}) {
        EXPECT_FALSE(has(p)) << "test pattern must not be excluded: " << p;
    }
}

TEST(DefaultExcludeContract, IncludesMinifiedAndCacheArtifacts) {
    auto cfg = make_default_config();
    auto has = [&](const std::string& p) {
        return std::find(cfg.exclude.begin(), cfg.exclude.end(), p) !=
               cfg.exclude.end();
    };
    for (const auto* p : {"**/*.min.js", "**/*.min.css", "**/*.bundle.js",
                           "**/*.chunk.js", "**/*.min.map",
                           "**/__pycache__/**", "**/*.pyc",
                           "**/Thumbs.db", "**/desktop.ini",
                           "**/logs/**", "**/*.log",
                           "**/*.swp", "**/*.swo", "**/*~"}) {
        EXPECT_TRUE(has(p)) << "missing cache/minified exclude: " << p;
    }
}

TEST(DefaultExcludeContract, IncludesAllBinaryAssetExtensions) {
    auto cfg = make_default_config();
    auto has = [&](const std::string& p) {
        return std::find(cfg.exclude.begin(), cfg.exclude.end(), p) !=
               cfg.exclude.end();
    };
    // Fonts, images, video, audio, office docs.
    const char* font_video[] = {
        "**/*.avif", "**/*.webp", "**/*.wasm",
        "**/*.woff", "**/*.woff2", "**/*.ttf", "**/*.eot", "**/*.otf",
        "**/*.mp4", "**/*.avi", "**/*.mov", "**/*.wmv", "**/*.flv",
        "**/*.mkv", "**/*.webm", "**/*.m4v",
        "**/*.mpg", "**/*.mpeg", "**/*.3gp", "**/*.ogv",
    };
    for (const auto* p : font_video) {
        EXPECT_TRUE(has(p)) << "missing font/video exclude: " << p;
    }
    const char* audio[] = {"**/*.mp3", "**/*.wav", "**/*.flac",
                            "**/*.aac", "**/*.ogg", "**/*.wma",
                            "**/*.m4a", "**/*.aiff", "**/*.ape"};
    for (const auto* p : audio) {
        EXPECT_TRUE(has(p)) << "missing audio exclude: " << p;
    }
    const char* office[] = {"**/*.doc", "**/*.docx", "**/*.docm",
                             "**/*.xls", "**/*.xlsx", "**/*.xlsm",
                             "**/*.xlsb", "**/*.xlt", "**/*.xltx",
                             "**/*.xltm", "**/*.xlam",
                             "**/*.ppt", "**/*.pptx", "**/*.pptm",
                             "**/*.pps", "**/*.ppsx", "**/*.ppsm",
                             "**/*.pot", "**/*.potx", "**/*.potm",
                             "**/*.odt", "**/*.ods", "**/*.odp",
                             "**/*.rtf", "**/*.pages", "**/*.numbers",
                             "**/*.key"};
    for (const auto* p : office) {
        EXPECT_TRUE(has(p)) << "missing office exclude: " << p;
    }
}

// ---------------------------------------------------------------------------
// FileScanner::match_glob on default patterns: exercise representative paths
// to lock semantic behavior (NOT just pattern presence).
// ---------------------------------------------------------------------------

namespace {

// Lookup helper: does any default-exclude pattern match `rel_path`?
bool excluded_by_default(const std::vector<std::string>& patterns,
                         std::string_view rel_path) {
    for (const auto& p : patterns) {
        if (FileScanner::match_glob(p, rel_path)) return true;
    }
    return false;
}

}  // namespace

TEST(DefaultExcludeMatchGlob, GitDirectoryExcluded) {
    auto cfg = make_default_config();
    EXPECT_TRUE(excluded_by_default(cfg.exclude, ".git/HEAD"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, ".git/config"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "src/.git/HEAD"));
}

TEST(DefaultExcludeMatchGlob, NodeModulesExcluded) {
    auto cfg = make_default_config();
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "node_modules/lodash/index.js"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "frontend/node_modules/x.js"));
}

TEST(DefaultExcludeMatchGlob, BuildDirectoriesExcluded) {
    auto cfg = make_default_config();
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "build/main.o"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "dist/bundle.js"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "target/release/foo"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "out/lib.so"));
}

TEST(DefaultExcludeMatchGlob, MinifiedAssetsExcluded) {
    auto cfg = make_default_config();
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "vendor/jquery.min.js"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "styles/main.min.css"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "dist/app.bundle.js"));
}

TEST(DefaultExcludeMatchGlob, TestFilesIndexed) {
    // Grep-parity: first-party test code must be searchable by default.
    auto cfg = make_default_config();
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "pkg/foo_test.go"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "src/test_helper.py"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "src/CalculatorTest.java"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "app/components/Button.test.tsx"));
}

TEST(DefaultExcludeMatchGlob, TestDirectoriesIndexed) {
    auto cfg = make_default_config();
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "tests/integration/foo.go"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "src/__tests__/x.js"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "pkg/testdata/sample.json"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "internal/fixtures/data.yml"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "ui/src/records/list.js"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "public/app.js"));
}

TEST(DefaultExcludeMatchGlob, NormalSourceFilesNotExcluded) {
    auto cfg = make_default_config();
    // Production code that must remain indexable.
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "src/main.go"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "lib/utils.py"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "app/handlers/auth.ts"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "include/lci/config.h"));
}

TEST(DefaultExcludeMatchGlob, TempDirLikePathsNotFalsePositive) {
    // Multi-component paths whose intermediate directory contains
    // `test_` as a substring must not be excluded. This was the
    // original watcher bug: temp dir `lci_watcher_test_42` was getting
    // filtered out by `**/test_*` because the glob was over-greedy.
    auto cfg = make_default_config();
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "main.go"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "src/normal.go"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "atest.go"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "my_helper.go"));

    // Strict: regression guards for the cross-component-substring bug.
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "lci_watcher_test_42/main.go"))
        << "Temp dir containing 'test_' as substring must not be excluded";
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "my_research_tool/index.py"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "atest_helper/x.go"));
}

TEST(DefaultExcludeMatchGlob, BinaryAssetsExcluded) {
    auto cfg = make_default_config();
    // Note: common image formats like .png, .jpg, .gif are NOT in the
    // default exclude list — only specific font/video/audio formats are.
    // If that policy changes, expand this test.
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "src/data/audio.mp3"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "docs/diagram.docx"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "design/preview.webp"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "build/output.wasm"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "videos/intro.mp4"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "fonts/inter.woff2"));
}

TEST(DefaultExcludeMatchGlob, CommonImageFormatsNotExcludedByDefault) {
    // Lock the current policy: .png/.jpg/.gif are intentionally indexable.
    // (Some users want OCR/alt-text indexing; default policy keeps them in.)
    auto cfg = make_default_config();
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "assets/logo.png"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "img/icon.jpg"));
    EXPECT_FALSE(excluded_by_default(cfg.exclude, "graphics/sprite.gif"));
}

TEST(DefaultExcludeMatchGlob, PythonCacheArtifactsExcluded) {
    auto cfg = make_default_config();
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "__pycache__/module.cpython-310.pyc"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "src/foo.pyc"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "app/__pycache__/x.pyc"));
}

TEST(DefaultExcludeMatchGlob, LogFilesExcluded) {
    auto cfg = make_default_config();
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "server.log"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "logs/access.log"));
    EXPECT_TRUE(excluded_by_default(cfg.exclude, "var/logs/app.log"));
}

TEST(DefaultExcludeMatchGlob, NoDuplicatePatterns) {
    auto cfg = make_default_config();
    std::vector<std::string> sorted = cfg.exclude;
    std::sort(sorted.begin(), sorted.end());
    int dup_count = 0;
    for (size_t i = 1; i < sorted.size(); ++i) {
        if (sorted[i] == sorted[i - 1]) ++dup_count;
    }
    EXPECT_EQ(dup_count, 0);
}

// ---------------------------------------------------------------------------
// Load config from missing file returns defaults
// ---------------------------------------------------------------------------
TEST(LoadConfigTest, MissingFileReturnsDefaults) {
    auto result = load_config("/nonexistent/path/that/does/not/exist");
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.project.root, "/nonexistent/path/that/does/not/exist");
    EXPECT_EQ(result.config.version, 1);
}

// ---------------------------------------------------------------------------
// Load config from KDL content
// ---------------------------------------------------------------------------
class KdlConfigTest : public ::testing::Test {
  protected:
    fs::path temp_dir_;

    void SetUp() override {
        temp_dir_ = lci::test::unique_temp_dir("lci_config_test_");
        fs::create_directories(temp_dir_);
    }

    void TearDown() override {
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
    }

    void write_kdl(const std::string& content) {
        std::ofstream f(temp_dir_ / ".lci.kdl");
        f << content;
    }
};

TEST_F(KdlConfigTest, ReplacesComponentFunctionExtensions) {
    write_kdl(R"(
naming {
    component_function_extensions ".jsx" ".CUSTOM"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_EQ(result.config.naming.component_function_extensions,
              (std::vector<std::string>{".jsx", ".custom"}));
}

TEST_F(KdlConfigTest, RejectsInvalidComponentFunctionExtension) {
    write_kdl(R"(
naming {
    component_function_extensions "tsx"
}
)");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
    EXPECT_NE(result.error.find("beginning with '.'"), std::string::npos);
}

TEST_F(KdlConfigTest, ParsesProjectSection) {
    write_kdl(R"(
project {
    name "my-project"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.project.name, "my-project");
}

TEST_F(KdlConfigTest, ParsesExcludeSection) {
    write_kdl(R"(
exclude "**/real_projects/**"
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.config.exclude.size(), 1u);
    EXPECT_EQ(result.config.exclude[0], "**/real_projects/**");
}

TEST_F(KdlConfigTest, ParsesIncludeInlineForm) {
    write_kdl(R"(
include "*.rs" "*.zig"
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_EQ(result.config.include,
              (std::vector<std::string>{"*.rs", "*.zig"}));
}

// The block form used to lex the quoted patterns as "unexpected tokens"
// and parse to ZERO patterns — the server then fail-opened onto the
// defaults and indexed everything.
TEST_F(KdlConfigTest, ParsesIncludeBlockForm) {
    write_kdl(R"(
include {
    "*.rs"
    "*.zig"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_EQ(result.config.include,
              (std::vector<std::string>{"*.rs", "*.zig"}));
}

TEST_F(KdlConfigTest, ParsesIncludeMixedInlineAndBlockForm) {
    write_kdl(R"(
include "*.rs" {
    "*.zig"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_EQ(result.config.include,
              (std::vector<std::string>{"*.rs", "*.zig"}));
}

// A present-but-empty include section is a config error, not a silent
// fall-open onto the default corpus (karpathy #6: fail fast).
TEST_F(KdlConfigTest, RejectsEmptyIncludeSection) {
    write_kdl(R"(
include {
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("include"), std::string::npos);
}

TEST_F(KdlConfigTest, ParsesIndexSection) {
    write_kdl(R"(
index {
    max_file_count 5000
    follow_symlinks true
    watch_debounce_ms 500
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.index.max_file_count, 5000);
    EXPECT_TRUE(result.config.index.follow_symlinks);
    EXPECT_EQ(result.config.index.watch_debounce_ms, 500);
}

TEST_F(KdlConfigTest, ParsesServerSection) {
    write_kdl(R"(
server {
    idle_timeout_sec 300
    max_instances 4
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.server.idle_timeout_sec, 300);
    EXPECT_EQ(result.config.server.max_instances, 4);
}

TEST_F(KdlConfigTest, ServerSectionDefaults) {
    write_kdl("project { name \"x\" }\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.server.idle_timeout_sec, 1800);
    EXPECT_EQ(result.config.server.max_instances, 8);
}

TEST_F(KdlConfigTest, ParsesPerformanceSection) {
    write_kdl(R"(
performance {
    max_memory_mb 1024
    max_goroutines 8
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.performance.max_memory_mb, 1024);
    EXPECT_EQ(result.config.performance.max_goroutines, 8);
}

TEST_F(KdlConfigTest, ParsesSearchSection) {
    write_kdl(R"(
search {
    default_context_lines 7
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.search.default_context_lines, 7);
}

TEST_F(KdlConfigTest, SearchRankingBlockIsAnUnknownKeyWarning) {
    // search.ranking.* (SearchRankingConfig) had no production reader
    // anywhere and was deleted; an old .lci.kdl that still has a `ranking`
    // block gets the standard unknown-key warning, not a parse error, so
    // it keeps loading on the newer binary.
    write_kdl(R"(
search {
    ranking {
        enabled true
    }
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    bool warned = false;
    for (const auto& w : result.warnings) {
        if (w.find("ranking") != std::string::npos) warned = true;
    }
    EXPECT_TRUE(warned);
}

TEST_F(KdlConfigTest, ParsesComments) {
    write_kdl(R"(
// This is a comment
project {
    name "test" // inline comment
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.project.name, "test");
}

TEST_F(KdlConfigTest, ParsesRealLciConfig) {
    write_kdl(R"(
// LCI Configuration
project {
    name "lci"
}

exclude "**/real_projects/**"
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.project.name, "lci");
    ASSERT_EQ(result.config.exclude.size(), 1u);
    EXPECT_EQ(result.config.exclude[0], "**/real_projects/**");
}

// ---------------------------------------------------------------------------
// .lci.kdl file-load default contract: the Go reference binary is retired,
// and make_kdl_base_config used to force a Go-parity base
// (watch_mode=false, watch_debounce_ms=0, max_goroutines=4) onto every
// project that had a .lci.kdl file, even one that never mentions those
// keys. That silently disabled watch mode for any project with a config
// file. A .lci.kdl with no `index`/`performance` block now yields the SAME
// struct defaults as the no-file path.
// ---------------------------------------------------------------------------
TEST_F(KdlConfigTest, FileWithoutIndexBlockKeepsStructDefaults) {
    // A .lci.kdl with only a performance block — no `index` block at all.
    write_kdl("performance {\n  max_goroutines 8\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;

    EXPECT_TRUE(result.config.index.respect_gitignore);
    EXPECT_TRUE(result.config.index.watch_mode)
        << "a project with a .lci.kdl that never mentions watch_mode must "
           "still default to watch mode ON, same as the no-file path";
    EXPECT_EQ(result.config.index.watch_debounce_ms, 300);

    EXPECT_EQ(result.config.index.max_file_size, 10 * 1024 * 1024);
    EXPECT_EQ(result.config.index.max_total_size_mb, 500);
    EXPECT_EQ(result.config.index.max_file_count, 50000);
    EXPECT_FALSE(result.config.index.follow_symlinks);

    // performance: max_goroutines came from the file (8); the default
    // (0 = auto-detect) is untouched by loading a project file.
    EXPECT_EQ(result.config.performance.max_goroutines, 8);
}

TEST_F(KdlConfigTest, ProjectFileWithoutWatchModeKeyStaysWatchModeOn) {
    // Regression pin for the removed Go-parity base layer: any .lci.kdl,
    // even one with an index block that never mentions watch_mode, keeps
    // watch mode on by default.
    write_kdl("index {\n  max_file_count 1000\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_TRUE(result.config.index.watch_mode);
    EXPECT_EQ(result.config.index.watch_debounce_ms, 300);
    // load_config runs validate_config, which substitutes the 0 (auto)
    // default for max_goroutines with the host's hardware concurrency —
    // just confirm it was substituted (host-dependent, so not pinned to a
    // literal value) rather than left at the removed Go-parity constant.
    EXPECT_GT(result.config.performance.max_goroutines, 0);
}

TEST_F(KdlConfigTest, FileWithExplicitIndexBlockStillHonorsFileValues) {
    // An index block that explicitly sets respect_gitignore true must win.
    write_kdl("index {\n  respect_gitignore true\n  watch_mode true\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_TRUE(result.config.index.respect_gitignore);
    EXPECT_TRUE(result.config.index.watch_mode);
}

TEST(LoadConfigTest, MissingFilePathKeepsRicherNoFileDefaults) {
    // The no-.lci.kdl path must be UNCHANGED: Go's config.go Load() sets
    // respect_gitignore true / watch_mode true / watch_debounce_ms 300.
    auto result = load_config("/nonexistent/path/that/does/not/exist");
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.config.index.respect_gitignore);
    EXPECT_TRUE(result.config.index.watch_mode);
    EXPECT_EQ(result.config.index.watch_debounce_ms, 300);
}

// ---------------------------------------------------------------------------
// Malformed KDL: graceful error, no crash / no hang
// ---------------------------------------------------------------------------
TEST_F(KdlConfigTest, RejectsKdlV2TrueToken) {
    write_kdl("index {\n  respect_gitignore #true\n}\n");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
    EXPECT_NE(result.error.find('#'), std::string::npos) << result.error;
}

TEST_F(KdlConfigTest, RejectsKdlV2FalseToken) {
    write_kdl("index {\n  respect_gitignore #false\n}\n");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
    EXPECT_NE(result.error.find('#'), std::string::npos) << result.error;
}

TEST_F(KdlConfigTest, RejectsBareHashToken) {
    write_kdl("index {\n  respect_gitignore #\n}\n");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
}

TEST_F(KdlConfigTest, RejectsUnknownHashKeyword) {
    write_kdl("index {\n  respect_gitignore #unknown\n}\n");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
}

TEST_F(KdlConfigTest, MalformedErrorReportsLineNumber) {
    write_kdl("project {\n  name \"ok\"\n}\nindex {\n  respect_gitignore #true\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("line 5"), std::string::npos) << result.error;
}

TEST_F(KdlConfigTest, RejectsUnterminatedString) {
    write_kdl("project {\n  name \"unfinished");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("unterminated string"), std::string::npos)
        << result.error;
}

TEST_F(KdlConfigTest, RejectsUnclosedBlock) {
    write_kdl("project {\n  name \"unfinished\"\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("unclosed block"), std::string::npos)
        << result.error;
}

TEST_F(KdlConfigTest, RejectsUnterminatedBlockComment) {
    write_kdl("project {\n  /* unfinished\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("unterminated block comment"),
              std::string::npos)
        << result.error;
}

// A malformed size value must fail loudly, not silently coerce to 0 — a zero
// max_file_size disables indexing entirely, so the bad line has to surface.
TEST_F(KdlConfigTest, RejectsMalformedMaxFileSize) {
    write_kdl("index {\n  max_file_size \"10XB\"\n}\n");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
    EXPECT_NE(result.error.find("max_file_size"), std::string::npos) << result.error;
}

TEST_F(KdlConfigTest, RejectsNonNumericMaxParseFileSize) {
    write_kdl("index {\n  max_parse_file_size \"garbage\"\n}\n");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
    EXPECT_NE(result.error.find("max_parse_file_size"), std::string::npos) << result.error;
}

TEST_F(KdlConfigTest, AcceptsWellFormedSuffixedSizes) {
    write_kdl("index {\n  max_file_size \"2MB\"\n  max_parse_file_size \"512KB\"\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_EQ(result.config.index.max_file_size, 2 * 1024 * 1024);
    EXPECT_EQ(result.config.index.max_parse_file_size, 512 * 1024);
}

// ---------------------------------------------------------------------------
// Wrong-typed values, unknown keys, tilde expansion, load-time validation
// ---------------------------------------------------------------------------
TEST_F(KdlConfigTest, WrongTypedKnownKeyIsAnError) {
    // `max_file_count "100"` used to leave the default in place with no
    // diagnostic: the user's setting silently never took effect.
    write_kdl("index {\n  max_file_count \"100\"\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("index.max_file_count"), std::string::npos)
        << result.error;
}

TEST_F(KdlConfigTest, WrongTypedBoolIsAnError) {
    write_kdl("index {\n  follow_symlinks \"yes\"\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("index.follow_symlinks"), std::string::npos)
        << result.error;
}

TEST_F(KdlConfigTest, WrongTypedStringIsAnError) {
    write_kdl("index {\n  overflow_policy 7\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("index.overflow_policy"), std::string::npos)
        << result.error;
}

TEST_F(KdlConfigTest, CorrectlyTypedValueStillApplies) {
    // Discrimination partner: the same keys, spelled right, must still load.
    write_kdl(
        "index {\n  max_file_count 42\n  follow_symlinks true\n"
        "  overflow_policy \"reject\"\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_EQ(result.config.index.max_file_count, 42);
    EXPECT_TRUE(result.config.index.follow_symlinks);
    EXPECT_EQ(result.config.index.overflow_policy, "reject");
}

// A .lci.kdl written for a binary that still knew these keys keeps loading,
// with one unknown-key warning for each. None of them had a reader, so a
// value of the wrong type or range is no error either.
TEST_F(KdlConfigTest, KeysNothingReadWarnAndStillLoad) {
    write_kdl(R"(
index {
    smart_size_control "yes"
    priority_mode 7
}
performance {
    debounce_ms 100
}
search {
    max_results -1
    max_context_lines -1
    enable_fuzzy true
    merge_file_results true
    ensure_complete_stmt false
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;

    const std::vector<std::string> expected = {
        "index.smart_size_control",  "index.priority_mode",
        "performance.debounce_ms",   "search.max_results",
        "search.max_context_lines",  "search.enable_fuzzy",
        "search.merge_file_results", "search.ensure_complete_stmt",
    };
    ASSERT_EQ(result.warnings.size(), expected.size());
    for (const auto& key : expected) {
        EXPECT_TRUE(std::any_of(
            result.warnings.begin(), result.warnings.end(),
            [&](const std::string& warning) {
                return warning.find("unknown config key '" + key + "'") !=
                       std::string::npos;
            }))
            << "no warning names " << key;
    }
}

TEST_F(KdlConfigTest, UnknownKeyWarnsButLoads) {
    write_kdl("search {\n  max_reuslts 42\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    ASSERT_EQ(result.warnings.size(), 1u);
    EXPECT_NE(result.warnings[0].find("search.max_reuslts"),
              std::string::npos)
        << result.warnings[0];
}

TEST_F(KdlConfigTest, UnknownTopLevelNodeWarns) {
    write_kdl("serch {\n  default_context_lines 4\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    ASSERT_EQ(result.warnings.size(), 1u);
    EXPECT_NE(result.warnings[0].find("serch"), std::string::npos)
        << result.warnings[0];
}

TEST_F(KdlConfigTest, KnownKeysProduceNoWarnings) {
    write_kdl(
        "search {\n  default_context_lines 4\n}\n"
        "index {\n  watch_mode true\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_TRUE(result.warnings.empty()) << result.warnings.front();
}

TEST_F(KdlConfigTest, TildeInProjectRootExpandsAgainstHome) {
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') GTEST_SKIP() << "no HOME";

    write_kdl("project {\n  root \"~/lci-tilde-probe\"\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_EQ(result.config.project.root,
              (fs::path(home) / "lci-tilde-probe").string());
    // The old behaviour appended the literal "~" as a path component.
    EXPECT_EQ(result.config.project.root.find('~'), std::string::npos);
}

TEST_F(KdlConfigTest, OutOfRangeInt64IsAnErrorNotAWrap) {
    // 4294968296 used to go through static_cast<int>(double): it wrapped to
    // 1000 and validated, silently applying a 1KB max_file_size.
    write_kdl("index {\n  max_file_size 4294968296\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("max_file_size"), std::string::npos)
        << result.error;
}

TEST_F(KdlConfigTest, OutOfRangeIntIsAnErrorNotUB) {
    // A double that exceeds INT_MAX makes double->int conversion UB; it must
    // be rejected as a validation error instead.
    write_kdl("index {\n  max_file_count 99999999999\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("max_file_count"), std::string::npos)
        << result.error;
}

TEST_F(KdlConfigTest, NonIntegerNumberIsAnError) {
    write_kdl("index {\n  max_file_count 1.5\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("max_file_count"), std::string::npos)
        << result.error;
}

TEST_F(KdlConfigTest, UnreadableRootComponentIsAnErrorNotTerminate) {
#ifdef _WIN32
    GTEST_SKIP() << "POSIX permission bits do not block traversal on Windows";
#else
    if (::geteuid() == 0) GTEST_SKIP() << "root bypasses permission checks";
    // fs::weakly_canonical on a root with an unreadable component threw
    // std::filesystem::filesystem_error out of load_config; load_config is
    // noexcept-by-contract for its callers, so this ended in std::terminate.
    fs::path blocked = temp_dir_ / "blocked";
    fs::create_directories(blocked / "sub");
    write_kdl("project {\n  root \"blocked/sub\"\n}\n");
    fs::permissions(blocked, fs::perms::none);
    auto result = load_config(temp_dir_.string());
    fs::permissions(blocked, fs::perms::owner_all);
    ASSERT_FALSE(result.ok());
    EXPECT_FALSE(result.error.empty());
#endif
}

TEST_F(KdlConfigTest, SourceNamesTheLoadedFile) {
    // S12's `lci config validate` must print which file a verdict refers to;
    // the loader records it here. Defaults-only loads have no source.
    write_kdl("project {\n  name \"sourced\"\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_EQ(result.source, (temp_dir_ / ".lci.kdl").string());
}

TEST(LoadConfigTest, DefaultsLoadHasNoSource) {
    auto result = load_config("/nonexistent/path/that/does/not/exist");
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.source.empty());
}

TEST_F(KdlConfigTest, LoadConfigValidatesRanges) {
    // validate_config used to run only for `lci config show`, so an
    // out-of-range value reached the indexer unchecked.
    write_kdl("performance {\n  max_memory_mb 10\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("max_memory_mb"), std::string::npos)
        << result.error;
}

TEST_F(KdlConfigTest, MaxMemoryMbZeroMeansAuto) {
    // The 0-means-auto default for max_memory_mb ran AFTER the <100 range
    // check, so the documented "0 = auto" value was rejected before the
    // default could apply.
    write_kdl("performance {\n  max_memory_mb 0\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_GT(result.config.performance.max_memory_mb, 0);
}

TEST_F(KdlConfigTest, LoadConfigAppliesSmartDefaults) {
    write_kdl("performance {\n  max_goroutines 0\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_GT(result.config.performance.max_goroutines, 0);
    EXPECT_GT(result.config.performance.parallel_file_workers, 0);
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------
TEST(ValidateConfigTest, AcceptsValidDefaults) {
    auto cfg = make_default_config();
    cfg.project.root = "/some/path";
    auto err = validate_config(cfg);
    EXPECT_TRUE(err.empty()) << err;
}

TEST(ValidateConfigTest, RejectsEmptyRoot) {
    auto cfg = make_default_config();
    cfg.project.root = "";
    auto err = validate_config(cfg);
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("root"), std::string::npos);
}

TEST(ValidateConfigTest, RejectsNegativeMaxFileSize) {
    auto cfg = make_default_config();
    cfg.project.root = "/some/path";
    cfg.index.max_file_size = -1;
    auto err = validate_config(cfg);
    EXPECT_FALSE(err.empty());
}

TEST(ValidateConfigTest, RejectsExcessiveMaxFileSize) {
    auto cfg = make_default_config();
    cfg.project.root = "/some/path";
    cfg.index.max_file_size = 200 * 1024 * 1024;
    auto err = validate_config(cfg);
    EXPECT_FALSE(err.empty());
}

TEST(ValidateConfigTest, RejectsLowMemory) {
    auto cfg = make_default_config();
    cfg.project.root = "/some/path";
    cfg.performance.max_memory_mb = 50;
    auto err = validate_config(cfg);
    EXPECT_FALSE(err.empty());
}

TEST(ValidateConfigTest, RejectsNegativeGoroutines) {
    auto cfg = make_default_config();
    cfg.project.root = "/some/path";
    cfg.performance.max_goroutines = -1;
    auto err = validate_config(cfg);
    EXPECT_FALSE(err.empty());
}

TEST(ValidateConfigTest, SetsSmartDefaults) {
    auto cfg = make_default_config();
    cfg.project.root = "/some/path";
    cfg.performance.max_goroutines = 0;
    cfg.performance.parallel_file_workers = 0;
    auto err = validate_config(cfg);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_GT(cfg.performance.max_goroutines, 0);
    EXPECT_GT(cfg.performance.parallel_file_workers, 0);
}

// ---------------------------------------------------------------------------
// Synonyms block
// ---------------------------------------------------------------------------
TEST(DefaultConfigTest, HasBuiltinSynonyms) {
    auto cfg = make_default_config();
    EXPECT_FALSE(cfg.synonyms.empty());
    EXPECT_TRUE(cfg.synonyms.in_same_group("delete", "remove"));
}

TEST_F(KdlConfigTest, ParsesSynonymGroup) {
    write_kdl(R"(
synonyms {
    group "foo" "bar" "baz"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_TRUE(result.config.synonyms.in_same_group("foo", "bar"));
    // Built-ins retained (no clear-all).
    EXPECT_TRUE(result.config.synonyms.in_same_group("delete", "remove"));
}

TEST_F(KdlConfigTest, SynonymGroupOverridesBuiltinViaSharedWord) {
    write_kdl(R"(
synonyms {
    group "get" "fetch"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_TRUE(result.config.synonyms.in_same_group("get", "fetch"));
    EXPECT_FALSE(result.config.synonyms.in_same_group("get", "load"));
}

TEST_F(KdlConfigTest, SynonymClearRemovesGroup) {
    write_kdl(R"(
synonyms {
    clear "update"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_FALSE(result.config.synonyms.in_same_group("update", "modify"));
    EXPECT_TRUE(result.config.synonyms.in_same_group("delete", "remove"));
}

TEST_F(KdlConfigTest, SynonymClearAllDropsBuiltins) {
    write_kdl(R"(
synonyms {
    clear-all
    group "foo" "bar"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    EXPECT_FALSE(result.config.synonyms.in_same_group("delete", "remove"));
    EXPECT_TRUE(result.config.synonyms.in_same_group("foo", "bar"));
}

TEST_F(KdlConfigTest, SynonymOneWordGroupIsError) {
    write_kdl(R"(
synonyms {
    group "lonely"
}
)");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
}

TEST_F(KdlConfigTest, SynonymDuplicateWordAcrossGroupsIsError) {
    write_kdl(R"(
synonyms {
    group "foo" "bar"
    group "foo" "qux"
}
)");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
}

TEST_F(KdlConfigTest, SynonymMisplacedClearAllIsError) {
    write_kdl(R"(
synonyms {
    group "foo" "bar"
    clear-all
}
)");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
}

// The attributes block is re-emitted as KDL text for the shared ruleset
// parser; the re-emission used to wrap string values in quotes without
// escaping, so a pattern containing '"' or '\' corrupted the document.
TEST_F(KdlConfigTest, AttributePatternsWithQuotesAndBackslashesRoundTrip) {
    write_kdl("attributes {\n"
              "    test \"src/\\\"quoted\\\"/\"\n"
              "    vendored \"win\\\\dir\\\\\"\n"
              "}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    ASSERT_EQ(result.config.attributes.size(), 2u);
    EXPECT_EQ(result.config.attributes[0].pattern, "src/\"quoted\"/");
    EXPECT_EQ(result.config.attributes[1].pattern, "win\\dir\\");
}

TEST_F(KdlConfigTest, ParsesAttributesSection) {
    write_kdl(R"(
attributes {
    test "src/legacy_tests/"
    vendored "*.iife.js" "ui/public/libs/"
    production "vendor/mycompany/"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    ASSERT_EQ(result.config.attributes.size(), 4u);
    EXPECT_EQ(result.config.attributes[0].attr, "test");
    EXPECT_EQ(result.config.attributes[0].pattern, "src/legacy_tests/");
    EXPECT_EQ(result.config.attributes[1].attr, "vendored");
    EXPECT_EQ(result.config.attributes[1].pattern, "*.iife.js");
    EXPECT_EQ(result.config.attributes[2].attr, "vendored");
    EXPECT_EQ(result.config.attributes[2].pattern, "ui/public/libs/");
    EXPECT_EQ(result.config.attributes[3].attr, "production");
}

// The attribute set is open: a name this build never shipped declares a new
// attribute rather than failing the load. The cost is that a typo ("vendered"
// for "vendored") becomes an attribute of its own instead of an error — which
// `lci config show` surfaces, and which is the price of letting a project name
// its own trees.
TEST_F(KdlConfigTest, AttributesUnknownNameDeclaresANewAttribute) {
    write_kdl(R"(
attributes {
    fixtures-only "testfixtures/"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    ASSERT_EQ(result.config.attributes.size(), 1u);
    EXPECT_EQ(result.config.attributes[0].attr, "fixtures-only");
    EXPECT_EQ(result.config.attributes[0].pattern, "testfixtures/");
}

// The full definition form: capabilities and rules, the same syntax the
// shipped ruleset is written in.
TEST_F(KdlConfigTest, AttributesDefinitionBlockIsRead) {
    write_kdl(R"(
attributes {
    internal-tooling rank=6 {
        activates "index" "search"
        dir "scripts" "tools"
        glob "*.tmpl"
    }
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok()) << result.error;
    ASSERT_EQ(result.config.attribute_defs.size(), 1u);
    const auto& def = result.config.attribute_defs[0];
    EXPECT_EQ(def.name, "internal-tooling");
    EXPECT_EQ(def.rank, 6);
    EXPECT_TRUE(def.activates(Capability::Search));
    EXPECT_FALSE(def.activates(Capability::Analysis));
    EXPECT_EQ(def.dirs, std::vector<std::string>({"scripts", "tools"}));
    EXPECT_EQ(def.globs, std::vector<std::string>({"*.tmpl"}));
}

// A malformed definition still fails the load: the open set is about NAMES,
// not about accepting nonsense inside a block.
TEST_F(KdlConfigTest, AttributesUnknownCapabilityIsError) {
    write_kdl(R"(
attributes {
    weird {
        activates "teleport"
    }
}
)");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
    EXPECT_NE(result.error.find("teleport"), std::string::npos) << result.error;
}

TEST_F(KdlConfigTest, AttributesTagWithoutPatternIsError) {
    write_kdl(R"(
attributes {
    test
}
)");
    auto result = load_config(temp_dir_.string());
    EXPECT_FALSE(result.ok());
}

TEST_F(KdlConfigTest, AttributesDefaultEmpty) {
    write_kdl("project {\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.config.attributes.empty());
}

// ---------------------------------------------------------------------------
// User-level defaults: $XDG_CONFIG_HOME/lci/config.kdl
// ---------------------------------------------------------------------------

// Hermeticity for the whole test binary: a developer's real
// ~/.config/lci/config.kdl must not leak into any test that calls
// load_config. UserConfigTest overrides per-test and restores this value.
class HermeticXdgEnv : public ::testing::Environment {
    void SetUp() override {
        setenv("XDG_CONFIG_HOME", "/nonexistent/lci-test-xdg", 1);
    }
};
[[maybe_unused]] const auto* const kHermeticXdg =
    ::testing::AddGlobalTestEnvironment(new HermeticXdgEnv);

class UserConfigTest : public ::testing::Test {
  protected:
    fs::path project_dir_;
    fs::path xdg_dir_;
    std::string saved_xdg_;
    bool had_xdg_{};

    void SetUp() override {
        project_dir_ = lci::test::unique_temp_dir("lci_usercfg_proj_");
        xdg_dir_ = lci::test::unique_temp_dir("lci_usercfg_xdg_");
        fs::create_directories(project_dir_);
        fs::create_directories(xdg_dir_ / "lci");
        if (const char* prev = std::getenv("XDG_CONFIG_HOME")) {
            had_xdg_ = true;
            saved_xdg_ = prev;
        }
        setenv("XDG_CONFIG_HOME", xdg_dir_.string().c_str(), 1);
    }

    void TearDown() override {
        if (had_xdg_) {
            setenv("XDG_CONFIG_HOME", saved_xdg_.c_str(), 1);
        } else {
            unsetenv("XDG_CONFIG_HOME");
        }
        std::error_code ec;
        fs::remove_all(project_dir_, ec);
        fs::remove_all(xdg_dir_, ec);
    }

    void write_user_config(const std::string& content) {
        std::ofstream f(xdg_dir_ / "lci" / "config.kdl");
        f << content;
    }

    void write_project_kdl(const std::string& content) {
        std::ofstream f(project_dir_ / ".lci.kdl");
        f << content;
    }
};

TEST_F(UserConfigTest, UserDefaultsApplyWithoutProjectFile) {
    write_user_config(R"(
index {
    max_total_size_mb 200
    overflow_policy "reject"
}
)");
    auto result = load_config(project_dir_.string());
    ASSERT_TRUE(result.error.empty()) << result.error;
    EXPECT_EQ(result.config.index.max_total_size_mb, 200);
    EXPECT_EQ(result.config.index.overflow_policy, "reject");
    // Untouched fields keep the rich no-file defaults.
    EXPECT_EQ(result.config.index.max_file_count, 50000);
    EXPECT_FALSE(result.config.exclude.empty());
}

TEST_F(UserConfigTest, UserDefaultsSurviveProjectFileThatOmitsThem) {
    write_user_config(R"(
index {
    max_total_size_mb 200
}
)");
    write_project_kdl(R"(
performance {
    max_goroutines 2
}
)");
    auto result = load_config(project_dir_.string());
    ASSERT_TRUE(result.error.empty()) << result.error;
    EXPECT_EQ(result.config.index.max_total_size_mb, 200);
    EXPECT_EQ(result.config.performance.max_goroutines, 2);
}

TEST_F(UserConfigTest, UserIncludeSurvivesWithNoProjectFile) {
    write_user_config(R"(
include {
    "*.rs"
}
)");
    auto result = load_config(project_dir_.string());
    ASSERT_TRUE(result.error.empty()) << result.error;
    ASSERT_EQ(result.config.include.size(), 1u);
    EXPECT_EQ(result.config.include[0], "*.rs");
}

TEST_F(UserConfigTest, ProjectIncludeExtendsRatherThanDropsUserInclude) {
    // A project file used to unconditionally clear include/exclude before
    // applying its own, so the user's ~/.config/lci/config.kdl include
    // list vanished the instant any project .lci.kdl existed — even one
    // that set its own include section. It should layer instead: the
    // project's patterns plus the user's, not the project's alone.
    write_user_config(R"(
include {
    "*.rs"
}
)");
    write_project_kdl(R"(
include {
    "*.zig"
}
)");
    auto result = load_config(project_dir_.string());
    ASSERT_TRUE(result.error.empty()) << result.error;
    ASSERT_EQ(result.config.include.size(), 2u);
    EXPECT_EQ(result.config.include[0], "*.zig");
    EXPECT_EQ(result.config.include[1], "*.rs");
}

TEST_F(UserConfigTest, ProjectFileOverridesUserDefaults) {
    write_user_config(R"(
index {
    max_total_size_mb 200
}
)");
    write_project_kdl(R"(
index {
    max_total_size_mb 300
}
)");
    auto result = load_config(project_dir_.string());
    ASSERT_TRUE(result.error.empty()) << result.error;
    EXPECT_EQ(result.config.index.max_total_size_mb, 300);
}

TEST_F(UserConfigTest, MalformedUserConfigFailsLoudly) {
    write_user_config("index { max_total_size_mb ");
    auto result = load_config(project_dir_.string());
    EXPECT_FALSE(result.error.empty());
}

TEST_F(UserConfigTest, NoUserFileMeansPlainDefaults) {
    auto result = load_config(project_dir_.string());
    ASSERT_TRUE(result.error.empty()) << result.error;
    EXPECT_EQ(result.config.index.max_total_size_mb, 500);
}

// -- insight { error_report } — the beta error-report gate --------------------

TEST_F(KdlConfigTest, ErrorReportDefaultsOff) {
    write_kdl("project {\n}\n");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.insight.error_report, "off");
}

TEST_F(KdlConfigTest, ParsesInsightErrorReport) {
    write_kdl(R"(
insight {
    error_report "capture"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.insight.error_report, "capture");
}

TEST_F(KdlConfigTest, ParsesInsightEntryPoints) {
    write_kdl(R"(
insight {
    entry_points "NewRouter" "URLParam" "Use"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.config.insight.entry_points.size(), 3u);
    EXPECT_EQ(result.config.insight.entry_points[0], "NewRouter");
    EXPECT_EQ(result.config.insight.entry_points[2], "Use");
}

TEST_F(KdlConfigTest, RejectsEmptyEntryPoints) {
    write_kdl(R"(
insight {
    entry_points
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
}

TEST_F(KdlConfigTest, RejectsInvalidErrorReportMode) {
    write_kdl(R"(
insight {
    error_report "sometimes"
}
)");
    auto result = load_config(temp_dir_.string());
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error.find("sometimes"), std::string::npos)
        << result.error;
}

TEST_F(KdlConfigTest, EnvOverrideBeatsFileAndValidates) {
    write_kdl(R"(
insight {
    error_report "off"
}
)");
    ::setenv("LCI_ERROR_REPORT", "on", 1);
    auto result = load_config(temp_dir_.string());
    ::unsetenv("LCI_ERROR_REPORT");
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config.insight.error_report, "on");

    ::setenv("LCI_ERROR_REPORT", "bogus", 1);
    auto bad = load_config(temp_dir_.string());
    ::unsetenv("LCI_ERROR_REPORT");
    ASSERT_FALSE(bad.ok());
    EXPECT_NE(bad.error.find("bogus"), std::string::npos) << bad.error;
}

// ---------------------------------------------------------------------------
// FileScanner: an explicit include pattern naming a hidden directory must
// reach it, even though hidden directories are skipped unconditionally by
// default (pipeline_scanner.cpp).
// ---------------------------------------------------------------------------

TEST(FileScannerHiddenDirTest, DefaultSkipsHiddenDirectories) {
    auto root = lci::test::unique_temp_dir("lci_hidden_dir_default_");
    fs::create_directories(root / ".github" / "workflows");
    {
        std::ofstream f(root / ".github" / "workflows" / "ci.yml");
        f << "name: ci\n";
    }
    {
        std::ofstream f(root / "visible.txt");
        f << "hi\n";
    }

    Config cfg = make_default_config();
    cfg.project.root = root.string();
    FileScanner scanner(cfg);
    auto result = scanner.scan(/*apply_budget=*/false);

    bool saw_hidden = false;
    for (const auto& t : result.tasks) {
        if (t.path.find(".github") != std::string::npos) saw_hidden = true;
    }
    EXPECT_FALSE(saw_hidden)
        << "hidden directories are skipped unconditionally by default";

    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(FileScannerHiddenDirTest, ExplicitIncludeReachesHiddenDirectory) {
    auto root = lci::test::unique_temp_dir("lci_hidden_dir_include_");
    fs::create_directories(root / ".github" / "workflows");
    {
        std::ofstream f(root / ".github" / "workflows" / "ci.yml");
        f << "name: ci\n";
    }

    Config cfg = make_default_config();
    cfg.project.root = root.string();
    cfg.include = {".github/**"};
    // Isolate the hidden-dir-skip behavior under test from the unrelated
    // "**/.*/**" default exclude pattern, which would otherwise re-hide
    // the same directory through a different mechanism.
    cfg.exclude.clear();
    FileScanner scanner(cfg);
    auto result = scanner.scan(/*apply_budget=*/false);

    bool saw_hidden = false;
    for (const auto& t : result.tasks) {
        if (t.path.find(".github/workflows/ci.yml") != std::string::npos) {
            saw_hidden = true;
        }
    }
    EXPECT_TRUE(saw_hidden)
        << "include { \".github/**\" } must reach the hidden directory "
           "it names, not just be defeated by the unconditional skip";

    std::error_code ec;
    fs::remove_all(root, ec);
}

}  // namespace
}  // namespace lci
