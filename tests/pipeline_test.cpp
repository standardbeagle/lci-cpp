#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/config/gitignore.h>
#include <lci/core/file_service.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/trigram.h>
#include <lci/indexing/binary_detector.h>
#include <lci/indexing/generated_artifacts.h>
#include <lci/indexing/pipeline.h>
#include <lci/indexing/pipeline_processor.h>
#include <lci/indexing/pipeline_progress.h>
#include <lci/indexing/pipeline_scanner.h>
#include <lci/indexing/pipeline_types.h>
#include <lci/indexing/master_index.h>

#include "unique_temp.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <fstream>
#include <map>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <cstdio>
#ifndef _WIN32
#include <unistd.h>  // geteuid
#endif

namespace lci {
namespace {

// -- Helper: create a temporary directory tree for scanner tests --------------

class TempDir {
  public:
    TempDir() {
        path_ = test::unique_temp_dir("lci_test_");
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& path() const { return path_; }

    void write_file(const std::string& rel_path,
                    const std::string& content) {
        auto full = path_ / rel_path;
        std::filesystem::create_directories(full.parent_path());
        std::ofstream f(full);
        f << content;
    }

    void create_dir(const std::string& rel_path) {
        std::filesystem::create_directories(path_ / rel_path);
    }

  private:
    std::filesystem::path path_;
};

// ---------------------------------------------------------------------------
// BinaryDetector
// ---------------------------------------------------------------------------

TEST(BinaryDetectorTest, RecognizesBinaryExtensions) {
    BinaryDetector det;
    EXPECT_TRUE(det.is_binary_by_extension("image.png"));
    EXPECT_TRUE(det.is_binary_by_extension("archive.zip"));
    EXPECT_TRUE(det.is_binary_by_extension("binary.exe"));
    EXPECT_TRUE(det.is_binary_by_extension("font.woff2"));
    EXPECT_TRUE(det.is_binary_by_extension("data.db"));
}

TEST(BinaryDetectorTest, AllowsTextExtensions) {
    BinaryDetector det;
    EXPECT_FALSE(det.is_binary_by_extension("main.go"));
    EXPECT_FALSE(det.is_binary_by_extension("script.py"));
    EXPECT_FALSE(det.is_binary_by_extension("app.js"));
    EXPECT_FALSE(det.is_binary_by_extension("style.min.css"));
    EXPECT_FALSE(det.is_binary_by_extension("bundle.min.js"));
}

TEST(BinaryDetectorTest, NoExtensionReturnsNonBinary) {
    BinaryDetector det;
    EXPECT_FALSE(det.is_binary_by_extension("Makefile"));
    EXPECT_FALSE(det.is_binary_by_extension("Dockerfile"));
}

TEST(BinaryDetectorTest, CaseInsensitiveExtension) {
    BinaryDetector det;
    EXPECT_TRUE(det.is_binary_by_extension("image.PNG"));
    EXPECT_TRUE(det.is_binary_by_extension("archive.ZIP"));
}

TEST(BinaryDetectorTest, MagicNumberDetectsGzip) {
    BinaryDetector det;
    std::string content = "\x1F\x8B\x08\x00rest of data";
    EXPECT_TRUE(det.is_binary_by_magic_number(content));
}

TEST(BinaryDetectorTest, MagicNumberDetectsPNG) {
    BinaryDetector det;
    std::string content = "\x89\x50\x4E\x47rest of image data";
    EXPECT_TRUE(det.is_binary_by_magic_number(content));
}

TEST(BinaryDetectorTest, MagicNumberDetectsELF) {
    BinaryDetector det;
    std::string content = "\x7F\x45\x4C\x46" "binary elf data";
    EXPECT_TRUE(det.is_binary_by_magic_number(content));
}

TEST(BinaryDetectorTest, TextContentNotBinary) {
    BinaryDetector det;
    EXPECT_FALSE(det.is_binary_by_magic_number("func main() {\n}\n"));
    EXPECT_FALSE(det.is_binary_by_magic_number(""));
}

TEST(BinaryDetectorTest, NullBytesDetectedAsBinary) {
    BinaryDetector det;
    // Create content with >1% null bytes
    std::string content(200, 'a');
    content[10] = '\0';
    content[20] = '\0';
    content[30] = '\0';
    EXPECT_TRUE(det.is_binary_by_magic_number(content));
}

TEST(BinaryDetectorTest, CombinedCheckUsesExtensionFirst) {
    BinaryDetector det;
    EXPECT_TRUE(det.is_binary("file.png", "text content"));
    EXPECT_FALSE(det.is_binary("file.go", "func main() {}"));
}

// ---------------------------------------------------------------------------
// GitignoreParser
// ---------------------------------------------------------------------------

TEST(GitignoreParserTest, ExactMatch) {
    GitignoreParser p;
    p.add_pattern("node_modules");
    EXPECT_TRUE(p.should_ignore("node_modules", false));
    EXPECT_TRUE(p.should_ignore("src/node_modules", false));
    EXPECT_FALSE(p.should_ignore("src/modules", false));
}

TEST(GitignoreParserTest, WildcardPattern) {
    GitignoreParser p;
    p.add_pattern("*.log");
    EXPECT_TRUE(p.should_ignore("error.log", false));
    EXPECT_TRUE(p.should_ignore("logs/debug.log", false));
    EXPECT_FALSE(p.should_ignore("main.go", false));
}

TEST(GitignoreParserTest, DirectoryPattern) {
    GitignoreParser p;
    p.add_pattern("build/");
    EXPECT_TRUE(p.should_ignore("build", true));
    EXPECT_TRUE(p.should_ignore("build/output.o", false));
    EXPECT_FALSE(p.should_ignore("rebuild", false));
}

TEST(GitignoreParserTest, NegationPattern) {
    GitignoreParser p;
    p.add_pattern("*.log");
    p.add_pattern("!important.log");
    EXPECT_TRUE(p.should_ignore("error.log", false));
    EXPECT_FALSE(p.should_ignore("important.log", false));
}

TEST(GitignoreParserTest, AbsolutePattern) {
    GitignoreParser p;
    p.add_pattern("/dist");
    EXPECT_TRUE(p.should_ignore("dist", false));
    EXPECT_FALSE(p.should_ignore("src/dist", false));
}

TEST(GitignoreParserTest, DoubleStarPattern) {
    GitignoreParser p;
    p.add_pattern("**/*.test.js");
    EXPECT_TRUE(p.should_ignore("app.test.js", false));
    EXPECT_TRUE(p.should_ignore("src/deep/nested/app.test.js", false));
}

TEST(GitignoreParserTest, SingleStarDoesNotCrossSlash) {
    // Regression guard: single `*` must not slide across `/`.
    GitignoreParser p;
    p.add_pattern("test_*");
    // Basename starting with test_ — matches at any depth via suffix walk.
    EXPECT_TRUE(p.should_ignore("test_helper.go", false));
    EXPECT_TRUE(p.should_ignore("test_other_file", false));
    EXPECT_TRUE(p.should_ignore("dir/test_a.go", false));
    // Basename NOT starting with test_ — must not match (no substring slide).
    EXPECT_FALSE(p.should_ignore("atest.go", false));
    EXPECT_FALSE(p.should_ignore("dir/atest_a.go", false));
    EXPECT_FALSE(p.should_ignore("normal_file.go", false));
}

TEST(GitignoreParserTest, StarOnlyMatchesNonSlashWithinComponent) {
    GitignoreParser p;
    p.add_pattern("*.log");
    EXPECT_TRUE(p.should_ignore("app.log", false));
    EXPECT_TRUE(p.should_ignore("subdir/app.log", false));  // suffix-walk
    EXPECT_FALSE(p.should_ignore("appLog", false));
    EXPECT_FALSE(p.should_ignore("logfile", false));
}

TEST(GitignoreParserTest, DoubleStarMatchesAcrossComponents) {
    GitignoreParser p;
    p.add_pattern("**/build/**");
    EXPECT_TRUE(p.should_ignore("build/output.o", false));
    EXPECT_TRUE(p.should_ignore("src/build/output.o", false));
    EXPECT_TRUE(p.should_ignore("a/b/c/build/d/e.o", false));
    EXPECT_FALSE(p.should_ignore("notbuild/output.o", false));
}

TEST(GitignoreParserTest, QuestionMarkSingleChar) {
    GitignoreParser p;
    p.add_pattern("?.tmp");
    EXPECT_TRUE(p.should_ignore("a.tmp", false));
    EXPECT_TRUE(p.should_ignore("x.tmp", false));
    EXPECT_FALSE(p.should_ignore("ab.tmp", false));
    EXPECT_FALSE(p.should_ignore(".tmp", false));
}

TEST(GitignoreParserTest, RelativePathContract) {
    // Document the path contract via assertions: gitignore patterns
    // are matched against project-rel paths, never absolute.
    GitignoreParser p;
    p.add_pattern("logs/");
    // Relative path: match.
    EXPECT_TRUE(p.should_ignore("logs/x.log", false));
    EXPECT_TRUE(p.should_ignore("nested/logs/x.log", false));
    // Absolute-like input is not the contract: passing such a path
    // is a caller bug. We don't enforce — just document.
}

TEST(GitignoreParserTest, SkipsCommentsAndEmptyLines) {
    GitignoreParser p;
    p.add_pattern("# this is a comment");
    p.add_pattern("");
    p.add_pattern("*.log");
    EXPECT_TRUE(p.should_ignore("error.log", false));
    EXPECT_FALSE(p.should_ignore("# this is a comment", false));
}

TEST(GitignoreParserTest, LoadFromFile) {
    TempDir dir;
    dir.write_file(".gitignore", "*.log\nbuild/\nnode_modules\n");

    GitignoreParser p;
    EXPECT_TRUE(p.load_gitignore(dir.path().string()));
    EXPECT_TRUE(p.should_ignore("error.log", false));
    EXPECT_TRUE(p.should_ignore("build", true));
    EXPECT_TRUE(p.should_ignore("node_modules", false));
}

TEST(GitignoreParserTest, MissingFileIsNotError) {
    GitignoreParser p;
    EXPECT_TRUE(p.load_gitignore("/nonexistent/path"));
}

TEST(GitignoreParserTest, GetExclusionPatterns) {
    GitignoreParser p;
    p.add_pattern("*.log");
    p.add_pattern("build/");

    auto patterns = p.get_exclusion_patterns();
    ASSERT_EQ(patterns.size(), 2u);
    EXPECT_EQ(patterns[0], "**/*.log");
    EXPECT_EQ(patterns[1], "**/build/**");
}

// ---------------------------------------------------------------------------
// Pipeline types
// ---------------------------------------------------------------------------

TEST(PipelineTypesTest, CalculateOptimalBuffers) {
    auto [task_buf, result_buf] = calculate_optimal_channel_buffers(100);
    EXPECT_GT(task_buf, 0);
    EXPECT_GT(result_buf, 0);
    EXPECT_LE(task_buf, pipeline_constants::kMaxTaskChannelBuffer);
    EXPECT_LE(result_buf, pipeline_constants::kMaxResultChannelBuffer);
}

TEST(PipelineTypesTest, BuffersCappedForLargeFileCounts) {
    auto [task_buf, result_buf] = calculate_optimal_channel_buffers(1'000'000);
    EXPECT_EQ(task_buf, pipeline_constants::kMaxTaskChannelBuffer);
    EXPECT_EQ(result_buf, pipeline_constants::kMaxResultChannelBuffer);
}

// ---------------------------------------------------------------------------
// BoundedQueue
// ---------------------------------------------------------------------------

TEST(BoundedQueueTest, PushAndPop) {
    BoundedQueue<int> q(10);
    EXPECT_TRUE(q.push(42));
    int val = 0;
    EXPECT_TRUE(q.pop(val));
    EXPECT_EQ(val, 42);
}

TEST(BoundedQueueTest, CloseUnblocksConsumer) {
    BoundedQueue<int> q(10);
    q.close();
    int val = 0;
    EXPECT_FALSE(q.pop(val));
}

TEST(BoundedQueueTest, CloseUnblocksProducer) {
    BoundedQueue<int> q(1);
    q.push(1);
    // Queue is full, close should unblock a blocked producer
    std::thread t([&] {
        // Allow main thread to call close first
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        q.close();
    });
    q.push(2);  // This will block briefly, then return false after close
    t.join();
}

TEST(BoundedQueueTest, MultiProducerMultiConsumer) {
    BoundedQueue<int> q(4);
    std::atomic<int> sum{0};
    constexpr int per_producer = 50;
    constexpr int producers = 4;
    constexpr int consumers = 2;

    std::vector<std::thread> prod_threads;
    for (int p = 0; p < producers; ++p) {
        prod_threads.emplace_back([&q, p] {
            for (int i = 0; i < per_producer; ++i) {
                q.push(p * per_producer + i + 1);
            }
        });
    }

    std::vector<std::thread> cons_threads;
    for (int c = 0; c < consumers; ++c) {
        cons_threads.emplace_back([&q, &sum] {
            int val;
            while (q.pop(val)) {
                sum.fetch_add(val, std::memory_order_relaxed);
            }
        });
    }

    for (auto& t : prod_threads) t.join();
    q.close();
    for (auto& t : cons_threads) t.join();

    // Sum of 1..200 = 20100
    EXPECT_EQ(sum.load(), 20100);
}

// ---------------------------------------------------------------------------
// FileScanner
// ---------------------------------------------------------------------------

TEST(FileScannerTest, NamesWhatARuleKeepsOutAndWhichRule) {
    TempDir dir;
    dir.write_file("main.go", "package main");
    dir.write_file(".gitignore", "Debug/\nsecret.go\n");
    dir.write_file("src/Debug/sink.go", "package debug");
    dir.write_file("secret.go", "package main");
    dir.write_file("api.generated.ts", "export {}");
    dir.write_file("node_modules/a/index.js", "1");
    dir.write_file("big.go", "package main // " + std::string(200, 'x'));

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.index.max_file_size = 100;

    std::map<std::string, std::string> left_out;
    for (const auto& entry : FileScanner(cfg).scan().left_out) {
        left_out.emplace(entry.path, entry.reason);
    }
    const std::map<std::string, std::string> expected = {
        {"api.generated.ts", "exclude pattern"},
        {"big.go", "larger than max_file_size"},
        {"node_modules/", "exclude pattern"},
        {"secret.go", ".gitignore"},
        {"src/Debug/", ".gitignore"}};
    EXPECT_EQ(left_out, expected);
}

TEST(FileScannerTest, LeavesOutWhatIsBinaryByItsContent) {
    TempDir dir;
    dir.write_file("main.go", "package main");
    dir.write_file("empty.go", "");
    dir.write_file("media/logo.ai", "%PDF-1.5 and more");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    FileScanner scanner(cfg);
    ScanResult result = scanner.scan();
    ASSERT_EQ(result.tasks.size(), 3u);
    scanner.leave_out_binary_content(result);
    EXPECT_EQ(result.tasks.size(), 2u);
    ASSERT_EQ(result.left_out.size(), 1u);
    EXPECT_EQ(result.left_out[0].path, "media/logo.ai");
    EXPECT_EQ(result.left_out[0].reason, "binary");
}

TEST(FileScannerTest, ScansDirectoryTree) {
    TempDir dir;
    dir.write_file("main.go", "package main");
    dir.write_file("src/lib.go", "package lib");
    dir.write_file("docs/readme.md", "# Readme");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    FileScanner scanner(cfg);
    auto tasks = scanner.scan().tasks;

    EXPECT_GE(tasks.size(), 3u);
    bool found_main = false;
    bool found_lib = false;
    for (const auto& t : tasks) {
        if (t.path.find("main.go") != std::string::npos) {
            found_main = true;
            EXPECT_EQ(t.language, "go");
            EXPECT_EQ(t.priority, 10);
        }
        if (t.path.find("lib.go") != std::string::npos) found_lib = true;
    }
    EXPECT_TRUE(found_main);
    EXPECT_TRUE(found_lib);
}

TEST(FileScannerTest, SkipsBinaryFiles) {
    TempDir dir;
    dir.write_file("main.go", "package main");
    dir.write_file("image.png", "fake png data");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    FileScanner scanner(cfg);
    auto tasks = scanner.scan().tasks;

    for (const auto& t : tasks) {
        EXPECT_EQ(t.path.find(".png"), std::string::npos);
    }
}

TEST(FileScannerTest, RespectsGitignore) {
    TempDir dir;
    dir.write_file(".gitignore", "*.log\nbuild/\n");
    dir.write_file("main.go", "package main");
    dir.write_file("error.log", "some log");
    dir.create_dir("build");
    dir.write_file("build/output.o", "binary");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.index.respect_gitignore = true;

    FileScanner scanner(cfg);
    auto tasks = scanner.scan().tasks;

    for (const auto& t : tasks) {
        EXPECT_EQ(t.path.find("error.log"), std::string::npos);
        EXPECT_EQ(t.path.find("build/"), std::string::npos);
    }
}

TEST(FileScannerTest, SkipsHiddenDirectories) {
    TempDir dir;
    dir.write_file("main.go", "package main");
    dir.write_file(".hidden/secret.go", "package hidden");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    FileScanner scanner(cfg);
    auto tasks = scanner.scan().tasks;

    for (const auto& t : tasks) {
        EXPECT_EQ(t.path.find(".hidden"), std::string::npos);
    }
}

// A bare include glob ("*.zig", no '/') is a basename match over the whole
// tree, like .gitignore — it used to anchor at the root and silently drop
// every nested file.
TEST(FileScannerTest, BareIncludeGlobMatchesNestedFiles) {
    TempDir dir;
    dir.write_file("root.zig", "const root = 1;");
    dir.write_file("sub/nested.zig", "const nested = 1;");
    dir.write_file("sub/skipme.go", "package skipme");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.include = {"*.zig"};

    FileScanner scanner(cfg);
    auto tasks = scanner.scan().tasks;

    bool found_root = false;
    bool found_nested = false;
    for (const auto& t : tasks) {
        if (t.path.find("root.zig") != std::string::npos) found_root = true;
        if (t.path.find("nested.zig") != std::string::npos) found_nested = true;
        EXPECT_EQ(t.path.find("skipme.go"), std::string::npos);
    }
    EXPECT_TRUE(found_root);
    EXPECT_TRUE(found_nested);
}

TEST(FileScannerTest, RespectsExclusionPatterns) {
    TempDir dir;
    dir.write_file("main.go", "package main");
    dir.write_file("vendor/dep.go", "package dep");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.exclude.push_back("vendor/**");

    FileScanner scanner(cfg);
    auto tasks = scanner.scan().tasks;

    for (const auto& t : tasks) {
        EXPECT_EQ(t.path.find("vendor"), std::string::npos);
    }
}

// An exclude ending in `/**` or `/*` covers everything under the directory,
// so the walk must stop AT the directory, not enter it and reject each file:
// `**/node_modules/**` matched node_modules/x but never "node_modules"
// itself, so every excluded tree was walked file by file.
TEST(FileScannerTest, TrailingWildcardExcludePrunesTheDirectory) {
    TempDir dir;
    dir.write_file("main.go", "package main");
    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.exclude = {"**/node_modules/**", "vendor/**", "out/*", "src/*.gen.go",
                   "**/gen/**"};
    FileScanner scanner(cfg);

    EXPECT_TRUE(scanner.directory_pruned("node_modules"));
    EXPECT_TRUE(scanner.directory_pruned("web/node_modules"));
    EXPECT_TRUE(scanner.directory_pruned("vendor"));
    EXPECT_TRUE(scanner.directory_pruned("out"));
    EXPECT_TRUE(scanner.directory_pruned("pkg/gen"));
    // Only the directory a trailing wildcard sits under is pruned.
    EXPECT_FALSE(scanner.directory_pruned("src"));
    EXPECT_FALSE(scanner.directory_pruned("web"));
    EXPECT_FALSE(scanner.directory_pruned("pkg/generated"));
    EXPECT_FALSE(scanner.directory_pruned("vendorized"));
}

// Neither walk over the tree, the scan's or the one that looks for nested
// .gitignore files, may enter an excluded directory: most repos also
// gitignore node_modules/, which hid that only the scan pruned by excludes.
TEST(FileScannerTest, ExcludedTreesAreWalkedByNeitherWalk) {
    auto walked = [](int packages) {
        TempDir dir;
        dir.write_file("src/main.go", "package main");
        dir.write_file("web/app.js", "function app() {}");
        for (int i = 0; i < packages; ++i) {
            dir.write_file(
                "node_modules/pkg" + std::to_string(i) + "/lib/index.js",
                "module.exports = 1;");
        }
        Config cfg = make_default_config();
        cfg.project.root = dir.path().string();
        return FileScanner(cfg).scan();
    };
    const ScanResult plain = walked(0);
    const ScanResult heavy = walked(20);

    ASSERT_GT(plain.dirs_walked, 1);
    ASSERT_GT(plain.gitignore_dirs_walked, 1);
    EXPECT_EQ(heavy.tasks.size(), plain.tasks.size());
    EXPECT_EQ(heavy.dirs_walked, plain.dirs_walked);
    EXPECT_EQ(heavy.gitignore_dirs_walked, plain.gitignore_dirs_walked);
}

TEST(FileScannerTest, RespectsMaxFileSize) {
    TempDir dir;
    dir.write_file("small.go", "package small");
    dir.write_file("large.go", std::string(200, 'x'));

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.index.max_file_size = 100;

    FileScanner scanner(cfg);
    auto tasks = scanner.scan().tasks;

    for (const auto& t : tasks) {
        EXPECT_EQ(t.path.find("large.go"), std::string::npos);
    }
}

// A source file larger than max_parse_file_size skips the tree-sitter parse
// (no symbols) but remains trigram-indexed for text search — bounding the
// worst-case parse cost on generated/minified blobs without losing grep.
TEST(MaxParseFileSize, OversizeSourceSkipsParseButStaysSearchable) {
    TempDir dir;
    dir.write_file("small.go",
                   "package p\nfunc smallFuncMarker() int { return 1 }\n");
    std::string big = "package p\nfunc bigFuncMarker() int { return 0 }\n";
    big.append(std::string(4096, '\n'));
    big.append("// trigram_token_xyzzy padding\n");
    while (big.size() < 3u * 1024 * 1024) big.append(big);  // grow past 2 MB
    dir.write_file("big.go", big);

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.index.max_parse_file_size = 2 * 1024 * 1024;

    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(dir.path().string()));

    // small file parsed -> symbol present; big file parse skipped -> absent.
    auto snapshot = index.ref_tracker().pin();
    EXPECT_NE(snapshot->find_symbol_by_name("smallFuncMarker"),
              nullptr);
    EXPECT_EQ(snapshot->find_symbol_by_name("bigFuncMarker"),
              nullptr);

    // The big file is still text-searchable (trigram path ran).
    auto hits = index.search("trigram_token_xyzzy", 0);
    EXPECT_FALSE(hits.empty());
}

TEST(FileScannerTest, DetectsSymlinkCycles) {
    TempDir dir;
    dir.write_file("main.go", "package main");
    dir.create_dir("sub");
    dir.write_file("sub/lib.go", "package lib");

    // Create a symlink cycle: sub/link -> ..
    std::error_code ec;
    std::filesystem::create_directory_symlink(
        dir.path(), dir.path() / "sub" / "link", ec);
    if (ec) {
        GTEST_SKIP() << "Symlink creation not supported: " << ec.message();
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.index.follow_symlinks = true;

    FileScanner scanner(cfg);
    // Must complete without infinite loop
    auto tasks = scanner.scan().tasks;
    EXPECT_GE(tasks.size(), 1u);
}

namespace {
// <tmp>/repo is the project root; <tmp>/outside holds a file the repo links to.
// A cloned repo can ship `notes.txt -> ~/.ssh/id_rsa`; indexing the link would
// serve the target through search and every MCP tool.
struct SymlinkEscapeFixture {
    TempDir dir;
    std::filesystem::path root;
    bool supported = true;
    SymlinkEscapeFixture() {
        dir.write_file("repo/main.go", "package main\n");
        dir.write_file("repo/inside.txt", "INSIDE_TOKEN\n");
        dir.write_file("outside/creds.txt", "TOPSECRET_TOKEN\n");
        root = dir.path() / "repo";
        std::error_code ec;
        std::filesystem::create_symlink(dir.path() / "outside" / "creds.txt",
                                        root / "notes.txt", ec);
        if (!ec) {
            std::filesystem::create_symlink(root / "inside.txt",
                                            root / "alias.txt", ec);
        }
        supported = !ec;
    }
    std::vector<std::string> scanned_names(bool follow) const {
        Config cfg = make_default_config();
        cfg.project.root = root.string();
        cfg.index.follow_symlinks = follow;
        std::vector<std::string> names;
        for (const auto& t : FileScanner(cfg).scan().tasks) {
            names.push_back(std::filesystem::path(t.path).filename().string());
        }
        std::sort(names.begin(), names.end());
        return names;
    }
};
}  // namespace

TEST(FileScannerTest, FileSymlinksAreSkippedWhenNotFollowing) {
    SymlinkEscapeFixture fx;
    if (!fx.supported) GTEST_SKIP() << "symlinks not supported";
    EXPECT_EQ(fx.scanned_names(false),
              (std::vector<std::string>{"inside.txt", "main.go"}));
}

TEST(FileScannerTest, FollowedSymlinksNeverEscapeTheRoot) {
    SymlinkEscapeFixture fx;
    if (!fx.supported) GTEST_SKIP() << "symlinks not supported";
    // alias.txt resolves inside the root and is kept; notes.txt resolves
    // outside it and is refused even though symlinks are followed.
    EXPECT_EQ(fx.scanned_names(true),
              (std::vector<std::string>{"alias.txt", "inside.txt", "main.go"}));
}

TEST(FileScannerTest, SortsByPriority) {
    TempDir dir;
    dir.write_file("readme.md", "# Readme");
    dir.write_file("main.go", "package main");
    dir.write_file("data.json", "{}");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    FileScanner scanner(cfg);
    auto tasks = scanner.scan().tasks;

    if (tasks.size() >= 2) {
        EXPECT_GE(tasks[0].priority, tasks[1].priority);
    }
}

// ---------------------------------------------------------------------------
// FileProcessor
// ---------------------------------------------------------------------------

TEST(FileProcessorTest, ProcessesFilesInParallel) {
    TempDir dir;
    dir.write_file("a.go", "package a\nfunc Hello() {}\n");
    dir.write_file("b.py", "def hello():\n    pass\n");
    dir.write_file("c.js", "function hello() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;

    auto [task_buf, result_buf] = calculate_optimal_channel_buffers(3);
    BoundedQueue<FileTask> task_queue(task_buf);
    BoundedQueue<ProcessedFile> result_queue(result_buf);

    // Enqueue tasks
    std::vector<std::string> files = {"a.go", "b.py", "c.js"};
    for (const auto& f : files) {
        FileTask t;
        t.path = (dir.path() / f).string();
        t.language = f.substr(f.rfind('.') + 1);
        t.size = 30;
        t.priority = 10;
        task_queue.push(std::move(t));
    }
    task_queue.close();

    FileProcessor processor(cfg, file_service, &trigram_idx);

    // Process with 2 workers
    processor.process(task_queue, result_queue, 2);

    // Collect results
    std::vector<ProcessedFile> results;
    ProcessedFile r;
    while (result_queue.pop(r)) {
        results.push_back(std::move(r));
    }

    EXPECT_EQ(results.size(), 3u);
    for (const auto& res : results) {
        EXPECT_EQ(res.stage, "completed");
        EXPECT_FALSE(res.has_error);
        EXPECT_NE(res.file_id, 0u);
    }
}

TEST(FileProcessorTest, SkipsBinaryContent) {
    TempDir dir;
    // Write a file with ELF magic number
    std::string elf_content = "\x7F\x45\x4C\x46" + std::string(100, 'x');
    dir.write_file("binary.dat", elf_content);

    Config cfg = make_default_config();

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;

    BoundedQueue<FileTask> task_queue(10);
    BoundedQueue<ProcessedFile> result_queue(10);

    FileTask t;
    t.path = (dir.path() / "binary.dat").string();
    t.language = "unknown";
    t.size = static_cast<int64_t>(elf_content.size());
    task_queue.push(std::move(t));
    task_queue.close();

    FileProcessor processor(cfg, file_service, &trigram_idx);
    processor.process(task_queue, result_queue, 1);

    ProcessedFile r;
    ASSERT_TRUE(result_queue.pop(r));
    EXPECT_EQ(r.stage, "binary_detection");
    EXPECT_TRUE(r.has_error);
}

TEST(FileProcessorTest, BucketsTrigrams) {
    TempDir dir;
    dir.write_file("code.go", "package main\nfunc main() {}\n");

    Config cfg = make_default_config();

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;

    BoundedQueue<FileTask> task_queue(10);
    BoundedQueue<ProcessedFile> result_queue(10);

    FileTask t;
    t.path = (dir.path() / "code.go").string();
    t.language = "go";
    t.size = 30;
    task_queue.push(std::move(t));
    task_queue.close();

    FileProcessor processor(cfg, file_service, &trigram_idx);
    processor.process(task_queue, result_queue, 1);

    ProcessedFile r;
    ASSERT_TRUE(result_queue.pop(r));
    EXPECT_EQ(r.stage, "completed");
}

TEST(FileProcessorTest, BackPressureWithSmallQueue) {
    TempDir dir;
    for (int i = 0; i < 20; ++i) {
        dir.write_file("file" + std::to_string(i) + ".go",
                       "package f" + std::to_string(i));
    }

    Config cfg = make_default_config();

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;

    // Very small result queue to force back-pressure
    BoundedQueue<FileTask> task_queue(5);
    BoundedQueue<ProcessedFile> result_queue(2);

    // Producer thread feeds tasks
    std::thread producer([&] {
        for (int i = 0; i < 20; ++i) {
            FileTask t;
            t.path = (dir.path() / ("file" + std::to_string(i) + ".go")).string();
            t.language = "go";
            t.size = 20;
            if (!task_queue.push(std::move(t))) break;
        }
        task_queue.close();
    });

    // Consumer thread drains results slowly
    std::atomic<int> count{0};
    std::thread consumer([&] {
        ProcessedFile r;
        while (result_queue.pop(r)) {
            count.fetch_add(1, std::memory_order_relaxed);
            // Simulate slow consumer
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    FileProcessor processor(cfg, file_service, &trigram_idx);
    processor.process(task_queue, result_queue, 2);

    producer.join();
    consumer.join();

    EXPECT_EQ(count.load(), 20);
}

// ---------------------------------------------------------------------------
// FileScanner - language detection
// ---------------------------------------------------------------------------

TEST(FileScannerTest, DetectsLanguages) {
    TempDir dir;
    dir.write_file("main.go", "package main");
    dir.write_file("app.py", "print('hello')");
    dir.write_file("index.ts", "const x = 1;");
    dir.write_file("lib.rs", "fn main() {}");
    // detect_language routes through the central language_map (language_info +
    // to_string(LangId)), so it emits the canonical, index-wide language names.
    // .tsx canonicalizes to "typescript" (not the old "tsx" drift) and .cs to
    // "csharp" (not the old "c_sharp" underscore divergence). These strings are
    // NOT load-bearing: FileTask/ProcessedFile.language is never read downstream
    // (grammar selection uses parser::language_from_extension; MCP output uses
    // to_string(LangId) directly), so aligning them fixes drift with no consumer
    // impact. Reverting the routing fix turns the assertions below RED.
    dir.write_file("App.tsx", "export default {};");
    dir.write_file("main.cpp", "int main() {}");
    // Central table adds the ESM/CJS TypeScript+JavaScript variants the old
    // hard-coded switch dropped, and reconciles .h to the C++ grammar superset.
    dir.write_file("esm.mjs", "export const x = 1;");
    dir.write_file("cjs.cjs", "module.exports = {};");
    dir.write_file("mod.mts", "export const y = 2;");
    dir.write_file("legacy.cts", "export const z = 3;");
    dir.write_file("svc.cs", "class C {}");
    dir.write_file("header.h", "int f(void);");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    FileScanner scanner(cfg);
    auto tasks = scanner.scan().tasks;

    absl::flat_hash_map<std::string, std::string> expected = {
        {"main.go", "go"},          {"app.py", "python"},
        {"index.ts", "typescript"}, {"lib.rs", "rust"},
        {"App.tsx", "typescript"},  {"main.cpp", "cpp"},
        {"esm.mjs", "javascript"},  {"cjs.cjs", "javascript"},
        {"mod.mts", "typescript"},  {"legacy.cts", "typescript"},
        {"svc.cs", "csharp"},       {"header.h", "cpp"},
    };

    for (const auto& t : tasks) {
        auto filename = std::filesystem::path(t.path).filename().string();
        auto it = expected.find(filename);
        if (it != expected.end()) {
            EXPECT_EQ(t.language, it->second) << "File: " << filename;
        }
    }
}

// ---------------------------------------------------------------------------
// ProgressTracker
// ---------------------------------------------------------------------------

TEST(ProgressTrackerTest, StartsInScanningPhase) {
    ProgressTracker tracker;
    auto p = tracker.get_progress();
    EXPECT_TRUE(p.is_scanning);
    EXPECT_EQ(p.files_processed, 0);
    EXPECT_EQ(p.total_files, 0);
    EXPECT_EQ(p.scanning_progress, 0.0);
    EXPECT_EQ(p.indexing_progress, 0.0);
}

TEST(ProgressTrackerTest, ProcessedTransitionNotSetTotalEndsScanningPhase) {
    // set_total() names the corpus size but the producer's batch-loads
    // (increment_scanned) are still running: the scan phase must stay live
    // — with is_scanning pinned off at set_total the /status reader never
    // saw a live scan count. The first processed file ends it.
    ProgressTracker tracker;
    tracker.set_total(100);
    auto p = tracker.get_progress();
    EXPECT_TRUE(p.is_scanning);
    EXPECT_EQ(p.total_files, 100);

    tracker.increment_processed("a.go");
    auto q = tracker.get_progress();
    EXPECT_FALSE(q.is_scanning);
    EXPECT_EQ(q.scanning_progress, 100.0);
    EXPECT_EQ(q.indexing_progress, 1.0);
}

TEST(ProgressTrackerTest, ScanningProgressEstimate) {
    ProgressTracker tracker;
    tracker.increment_scanned();
    auto p = tracker.get_progress();
    EXPECT_TRUE(p.is_scanning);
    EXPECT_EQ(p.scanning_progress, 50.0);
    EXPECT_EQ(p.indexing_progress, 0.0);
}

TEST(ProgressTrackerTest, TracksProcessedFiles) {
    ProgressTracker tracker;
    tracker.set_total(4);
    tracker.increment_processed("a.go");
    tracker.increment_processed("b.go");
    auto p = tracker.get_progress();
    EXPECT_EQ(p.files_processed, 2);
    EXPECT_EQ(p.indexing_progress, 50.0);
    EXPECT_EQ(p.current_file, "b.go");
}

TEST(ProgressTrackerTest, TracksIntegratedFiles) {
    ProgressTracker tracker;
    tracker.set_total(10);
    tracker.increment_integrated();
    tracker.increment_integrated();
    tracker.increment_integrated();
    EXPECT_EQ(tracker.integrated_count(), 3);
}

TEST(ProgressTrackerTest, CalculatesFilesPerSecond) {
    ProgressTracker tracker;
    tracker.set_total(100);
    tracker.increment_processed("file.go");
    // Allow a tiny bit of time to elapse so rate > 0.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto p = tracker.get_progress();
    EXPECT_GT(p.files_per_second, 0.0);
}

TEST(ProgressTrackerTest, CalculatesETA) {
    ProgressTracker tracker;
    tracker.set_total(100);
    for (int i = 0; i < 50; ++i) {
        tracker.increment_processed("f" + std::to_string(i));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    auto p = tracker.get_progress();
    EXPECT_GE(p.estimated_time_left.count(), 0);
}

TEST(ProgressTrackerTest, RecordsErrors) {
    ProgressTracker tracker;
    Error err;
    err.type = ErrorType::Indexing;
    err.file_path = "/bad.go";
    err.message = "parse failure";
    tracker.add_error(std::move(err));

    auto p = tracker.get_progress();
    ASSERT_EQ(p.errors.size(), 1u);
    EXPECT_EQ(p.errors[0].file_path, "/bad.go");
    EXPECT_EQ(p.errors[0].message, "parse failure");
}

TEST(ProgressTrackerTest, ConcurrentIncrements) {
    ProgressTracker tracker;
    tracker.set_total(400);

    constexpr int kThreads = 4;
    constexpr int kPerThread = 100;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&tracker, t] {
            for (int i = 0; i < kPerThread; ++i) {
                tracker.increment_processed(
                    "t" + std::to_string(t) + "_" + std::to_string(i));
            }
        });
    }
    for (auto& th : threads) th.join();

    auto p = tracker.get_progress();
    EXPECT_EQ(p.files_processed, kThreads * kPerThread);
    EXPECT_EQ(p.indexing_progress, 100.0);
}

// ---------------------------------------------------------------------------
// Pipeline (end-to-end)
// ---------------------------------------------------------------------------

TEST(PipelineTest, RunsThreeStages) {
    TempDir dir;
    dir.write_file("main.go", "package main\nfunc main() {}\n");
    dir.write_file("lib.go", "package lib\nfunc Helper() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;
    ReferenceTracker ref_tracker;
    PostingsIndex postings_idx;

    Pipeline pipeline(cfg, file_service, &trigram_idx,
                      &ref_tracker, &postings_idx);
    pipeline.run();

    EXPECT_GE(pipeline.integrator().file_count(), 2);
    auto p = pipeline.get_progress();
    EXPECT_FALSE(p.is_scanning);
    EXPECT_EQ(p.scanning_progress, 100.0);
    EXPECT_GE(p.files_processed, 2);
}

// Pins the run()/integrate() split: scanning and parsing must write
// NOTHING into the indexes, so a caller can hold the previous generation
// live for the whole parse phase and commit only when the run succeeds.
TEST(PipelineTest, ScanAndParseBuffersWithoutIntegrating) {
    TempDir dir;
    dir.write_file("main.go", "package main\nfunc main() {}\n");
    dir.write_file("lib.go", "package lib\nfunc Helper() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;
    ReferenceTracker ref_tracker;
    PostingsIndex postings_idx;

    Pipeline pipeline(cfg, file_service, &trigram_idx,
                      &ref_tracker, &postings_idx);
    pipeline.scan_and_parse();

    EXPECT_TRUE(pipeline.integrator().file_map().empty())
        << "scan_and_parse must not integrate";
    EXPECT_EQ(pipeline.integrator().file_count(), 0);

    pipeline.integrate();
    EXPECT_GE(pipeline.integrator().file_count(), 2);
}

TEST(PipelineTest, ProgressReportsCompletion) {
    TempDir dir;
    dir.write_file("a.go", "package a\nfunc A() {}\n");
    dir.write_file("b.py", "def b():\n    pass\n");
    dir.write_file("c.js", "function c() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;
    ReferenceTracker ref_tracker;
    PostingsIndex postings_idx;

    Pipeline pipeline(cfg, file_service, &trigram_idx,
                      &ref_tracker, &postings_idx);
    pipeline.run();

    auto p = pipeline.get_progress();
    EXPECT_EQ(p.total_files, p.files_processed);
    EXPECT_GT(p.files_per_second, 0.0);
    EXPECT_GE(p.elapsed.count(), 0);
}

TEST(PipelineTest, EmptyDirectoryCompletesCleanly) {
    TempDir dir;
    // No files written.

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;
    ReferenceTracker ref_tracker;
    PostingsIndex postings_idx;

    Pipeline pipeline(cfg, file_service, &trigram_idx,
                      &ref_tracker, &postings_idx);
    pipeline.run();

    EXPECT_EQ(pipeline.integrator().file_count(), 0);
    auto p = pipeline.get_progress();
    EXPECT_FALSE(p.is_scanning);
    EXPECT_EQ(p.total_files, 0);
}

TEST(PipelineTest, CancellationStopsPipeline) {
    TempDir dir;
    for (int i = 0; i < 50; ++i) {
        dir.write_file("file" + std::to_string(i) + ".go",
                       "package f" + std::to_string(i) + "\nfunc F() {}\n");
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;
    ReferenceTracker ref_tracker;
    PostingsIndex postings_idx;

    Pipeline pipeline(cfg, file_service, &trigram_idx,
                      &ref_tracker, &postings_idx);

    // Request stop before running; the pipeline should exit quickly.
    pipeline.request_stop();
    EXPECT_TRUE(pipeline.stop_requested());
    pipeline.run();

    // With pre-stop, scanner still runs synchronously, but the pipeline
    // should exit early after scanning.
    auto p = pipeline.get_progress();
    EXPECT_TRUE(pipeline.stop_requested());
}

TEST(PipelineTest, MidRunStopReturnsPromptly) {
    // Regression: request_stop() during run() used to deadlock. The
    // integrator loop breaks on the stop flag without draining, so with
    // more in-flight files than the bounded result_queue holds, workers
    // block forever in push() and process_thread.join() never returns.
    // Worker count is deliberately oversized relative to the result
    // buffer (max(16*ncpu, files/10)) so blocked pushes are guaranteed.
    // Sizing: the deadlock needs (files still in flight after the stop) >
    // result buffer (max(ncpu*k, files/10)); the stop fires after 100 files
    // are popped, so 1200 files leaves ~1100 in flight against a buffer of
    // ~120 — guaranteed regardless of core count. Per-file body is kept
    // small: everything popped before the stop is still integrated
    // serially and everything already queued is still parsed, so body size
    // is the test's wall-clock, not its discrimination (1000 funcs/file took
    // 20-30s and blew the budget under load).
    constexpr int kFiles = 1200;
    TempDir dir;
    std::string body = "package f\n";
    for (int fn = 0; fn < 150; ++fn) {
        body += "func F" + std::to_string(fn) + "(a int) int { return a }\n";
    }
    for (int i = 0; i < kFiles; ++i) {
        dir.write_file("file" + std::to_string(i) + ".go", body);
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.performance.parallel_file_workers = 256;

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;
    ReferenceTracker ref_tracker;
    PostingsIndex postings_idx;

    Pipeline pipeline(cfg, file_service, &trigram_idx,
                      &ref_tracker, &postings_idx);

    auto fut = std::async(std::launch::async, [&] { pipeline.run(); });

    // Stop once the run is well underway: all workers hold a task and the
    // task queue is full, yet hundreds of files remain — so after the stop
    // the unpopped results exceed the bounded result buffer.
    while (pipeline.get_progress().files_processed < 100 &&
           fut.wait_for(std::chrono::milliseconds(1)) !=
               std::future_status::ready) {
    }
    pipeline.request_stop();
    // The stop must land mid-run or the test proves nothing: a run that
    // finished before the stop exercises no blocked push.
    EXPECT_LT(pipeline.get_progress().files_processed, kFiles);

    if (fut.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
        // run() is deadlocked; its threads cannot be joined, so abort the
        // process to fail loudly instead of hanging the suite.
        ADD_FAILURE() << "pipeline.run() did not return after request_stop";
        std::abort();
    }
    fut.get();
    EXPECT_TRUE(pipeline.stop_requested());
}

TEST(PipelineTest, StopRequestedDefaultsFalse) {
    Config cfg = make_default_config();
    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;
    ReferenceTracker ref_tracker;
    PostingsIndex postings_idx;

    Pipeline pipeline(cfg, file_service, &trigram_idx,
                      &ref_tracker, &postings_idx);
    EXPECT_FALSE(pipeline.stop_requested());
}

// ============================================================================
// match_glob: comprehensive boundary tests.
// `?` matches single non-`/` char. `*` matches zero or more non-`/` chars.
// `**` matches zero or more characters across any boundary (multi-component).
// ============================================================================

TEST(MatchGlob, LiteralExactMatch) {
    EXPECT_TRUE(FileScanner::match_glob("foo.go", "foo.go"));
    EXPECT_FALSE(FileScanner::match_glob("foo.go", "bar.go"));
    EXPECT_FALSE(FileScanner::match_glob("foo.go", "foo.gob"));
    EXPECT_FALSE(FileScanner::match_glob("foo.go", "afoo.go"));
}

TEST(MatchGlob, EmptyPatternMatchesEmptyPath) {
    EXPECT_TRUE(FileScanner::match_glob("", ""));
    EXPECT_FALSE(FileScanner::match_glob("", "foo"));
    EXPECT_FALSE(FileScanner::match_glob("foo", ""));
}

TEST(MatchGlob, QuestionMarkMatchesSingleNonSlashChar) {
    EXPECT_TRUE(FileScanner::match_glob("a?c", "abc"));
    EXPECT_TRUE(FileScanner::match_glob("a?c", "axc"));
    EXPECT_FALSE(FileScanner::match_glob("a?c", "abbc"));
    EXPECT_FALSE(FileScanner::match_glob("a?c", "a/c"))
        << "`?` must not match path separator";
    EXPECT_FALSE(FileScanner::match_glob("a?c", "ac"));
}

TEST(MatchGlob, SingleStarMatchesZeroOrMoreNonSlashChars) {
    EXPECT_TRUE(FileScanner::match_glob("a*c", "ac"));
    EXPECT_TRUE(FileScanner::match_glob("a*c", "abc"));
    EXPECT_TRUE(FileScanner::match_glob("a*c", "abbbbc"));
    EXPECT_FALSE(FileScanner::match_glob("a*c", "a/c"))
        << "single `*` must not cross `/`";
    EXPECT_FALSE(FileScanner::match_glob("a*c", "abcd"));
}

TEST(MatchGlob, SingleStarStaysWithinComponent) {
    // Critical regression test: `*` rejects '/'.
    EXPECT_FALSE(FileScanner::match_glob("test_*", "dir/test_x"));
    EXPECT_TRUE(FileScanner::match_glob("test_*", "test_x"));
    EXPECT_FALSE(FileScanner::match_glob("test_*", "test_x/y.go"))
        << "`*` after literal must stop at path boundary";
}

TEST(MatchGlob, DoubleStarMatchesAcrossComponents) {
    EXPECT_TRUE(FileScanner::match_glob("**/foo.go", "foo.go"));
    EXPECT_TRUE(FileScanner::match_glob("**/foo.go", "a/foo.go"));
    EXPECT_TRUE(FileScanner::match_glob("**/foo.go", "a/b/c/foo.go"));
    EXPECT_FALSE(FileScanner::match_glob("**/foo.go", "foo.go.bak"));
    EXPECT_FALSE(FileScanner::match_glob("**/foo.go", "bar.go"));
}

TEST(MatchGlob, DoubleStarSlashMatchesZeroPathComponents) {
    EXPECT_TRUE(FileScanner::match_glob("**/foo", "foo"));
    EXPECT_TRUE(FileScanner::match_glob("**/foo", "a/foo"));
    EXPECT_TRUE(FileScanner::match_glob("**/foo", "a/b/foo"));
}

TEST(MatchGlob, DoubleStarAtEndMatchesEntireSubtree) {
    EXPECT_TRUE(FileScanner::match_glob("logs/**", "logs/app.log"));
    EXPECT_TRUE(FileScanner::match_glob("logs/**", "logs/sub/deep/x.log"));
    EXPECT_FALSE(FileScanner::match_glob("logs/**", "other/app.log"));
}

TEST(MatchGlob, TestStarPatternStaysInBasename) {
    // Key bug-fix case: `**/test_*` must match a basename starting with
    // `test_` but NOT match an intermediate path component containing
    // `test_` as a substring.
    EXPECT_TRUE(FileScanner::match_glob("**/test_*", "test_helper.go"));
    EXPECT_TRUE(FileScanner::match_glob("**/test_*", "src/test_helper.go"));
    EXPECT_TRUE(FileScanner::match_glob("**/test_*", "a/b/test_x.py"));

    // Bug regression guards:
    EXPECT_FALSE(FileScanner::match_glob("**/test_*",
                                          "lci_watcher_test_42/main.go"))
        << "intermediate component containing 'test_' must not match **/test_*";
    EXPECT_FALSE(FileScanner::match_glob("**/test_*",
                                          "atest_helper/x.go"));
}

TEST(MatchGlob, StarUnderscoreTestStarMatchesAnywhereInBasename) {
    EXPECT_TRUE(FileScanner::match_glob("**/*_test.go", "pkg/foo_test.go"));
    EXPECT_TRUE(FileScanner::match_glob("**/*_test.go", "foo_test.go"));
    EXPECT_TRUE(FileScanner::match_glob("**/*_test.go", "a/b/c/x_test.go"));
    EXPECT_FALSE(FileScanner::match_glob("**/*_test.go", "pkg/foo.go"));
    EXPECT_FALSE(FileScanner::match_glob("**/*_test.go", "pkg/test.go"));
    EXPECT_FALSE(FileScanner::match_glob("**/*_test.go", "pkg/foo_test.py"));
}

TEST(MatchGlob, NodeModulesAtAnyDepth) {
    EXPECT_TRUE(FileScanner::match_glob("**/node_modules/**",
                                         "node_modules/lodash/index.js"));
    EXPECT_TRUE(FileScanner::match_glob("**/node_modules/**",
                                         "frontend/node_modules/x.js"));
    EXPECT_TRUE(FileScanner::match_glob("**/node_modules/**",
                                         "a/b/node_modules/c/d.js"));
    EXPECT_FALSE(FileScanner::match_glob("**/node_modules/**",
                                         "src/node_modules"))
        << "trailing /** requires at least one component after node_modules";
}

TEST(MatchGlob, DotDirectoryExclusion) {
    EXPECT_TRUE(FileScanner::match_glob("**/.git/**", ".git/HEAD"));
    EXPECT_TRUE(FileScanner::match_glob("**/.git/**", "src/.git/config"));
    EXPECT_FALSE(FileScanner::match_glob("**/.git/**", "git/HEAD"));
}

TEST(MatchGlob, MinifiedJsPattern) {
    EXPECT_TRUE(FileScanner::match_glob("**/*.min.js", "vendor/lib.min.js"));
    EXPECT_TRUE(FileScanner::match_glob("**/*.min.js", "lib.min.js"));
    EXPECT_FALSE(FileScanner::match_glob("**/*.min.js", "vendor/lib.js"));
    EXPECT_FALSE(FileScanner::match_glob("**/*.min.js", "lib.min.js.bak"));
}

TEST(MatchGlob, TestsDirAtAnyDepth) {
    EXPECT_TRUE(FileScanner::match_glob("**/tests/**", "tests/foo.go"));
    EXPECT_TRUE(FileScanner::match_glob("**/tests/**", "pkg/tests/foo.go"));
    EXPECT_TRUE(FileScanner::match_glob("**/tests/**", "a/b/tests/c/d.go"));
    EXPECT_FALSE(FileScanner::match_glob("**/tests/**", "testimony.go"));
}

TEST(MatchGlob, QuestionMarkBoundedByPathSep) {
    EXPECT_TRUE(FileScanner::match_glob("a/?", "a/b"));
    EXPECT_FALSE(FileScanner::match_glob("a/?", "a/bc"));
    EXPECT_FALSE(FileScanner::match_glob("a/?", "a/"));
}

TEST(MatchGlob, AllowsTrailingStarToMatchEmpty) {
    EXPECT_TRUE(FileScanner::match_glob("foo*", "foo"));
    EXPECT_TRUE(FileScanner::match_glob("foo*", "foobar"));
    EXPECT_FALSE(FileScanner::match_glob("foo*", "foo/bar"));
}

TEST(FileProcessorTest, MinifiedBundleSkipsParse) {
    TempDir dir;
    // Minified-bundle signature: one >4 KB line in a >64 KB file. A real
    // 1.36 MB minified babel bundle cost 4.4 GB of RSS through symbol
    // extraction before this gate existed.
    std::string minified = "var a=1;";
    minified.append(128 * 1024, 'x');
    minified += "\n";
    dir.write_file("bundle.js", minified);

    Config cfg = make_default_config();

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;

    BoundedQueue<FileTask> task_queue(10);
    BoundedQueue<ProcessedFile> result_queue(10);

    FileTask t;
    t.path = (dir.path() / "bundle.js").string();
    t.language = "javascript";
    t.size = static_cast<int64_t>(minified.size());
    task_queue.push(std::move(t));
    task_queue.close();

    FileProcessor processor(cfg, file_service, &trigram_idx);
    processor.process(task_queue, result_queue, 1);

    ProcessedFile r;
    ASSERT_TRUE(result_queue.pop(r));
    // Distinct from Oversize: this file is small. Labelling it oversized sent
    // anyone reading the diagnostics to the wrong knob.
    EXPECT_EQ(r.parse_skip_reason, ParseSkipReason::MinifiedBundle);
    EXPECT_TRUE(r.symbols.empty());
}

TEST(FileProcessorTest, OversizeSkipIsDistinctFromMinified) {
    TempDir dir;
    // Ordinary, non-minified source, just over the parse cap.
    std::string big;
    while (big.size() < 200 * 1024) big += "function f() { return 1; }\n";
    dir.write_file("big.js", big);

    Config cfg = make_default_config();
    cfg.index.max_parse_file_size = 64 * 1024;

    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;

    BoundedQueue<FileTask> task_queue(10);
    BoundedQueue<ProcessedFile> result_queue(10);

    FileTask t;
    t.path = (dir.path() / "big.js").string();
    t.language = "javascript";
    t.size = static_cast<int64_t>(big.size());
    task_queue.push(std::move(t));
    task_queue.close();

    FileProcessor processor(cfg, file_service, &trigram_idx);
    processor.process(task_queue, result_queue, 1);

    ProcessedFile r;
    ASSERT_TRUE(result_queue.pop(r));
    EXPECT_EQ(r.parse_skip_reason, ParseSkipReason::Oversize);
    EXPECT_TRUE(r.symbols.empty());
}

TEST(FileProcessorTest, UnsupportedGrammarIsRecordedNotSilent) {
    TempDir dir;
    dir.write_file("notes.xyzzy", "just some text\n");

    Config cfg = make_default_config();
    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;

    BoundedQueue<FileTask> task_queue(10);
    BoundedQueue<ProcessedFile> result_queue(10);

    FileTask t;
    t.path = (dir.path() / "notes.xyzzy").string();
    t.size = 15;
    task_queue.push(std::move(t));
    task_queue.close();

    FileProcessor processor(cfg, file_service, &trigram_idx);
    processor.process(task_queue, result_queue, 1);

    ProcessedFile r;
    ASSERT_TRUE(result_queue.pop(r));
    // Was indistinguishable from a successful extraction that found nothing.
    EXPECT_EQ(r.parse_skip_reason, ParseSkipReason::UnsupportedGrammar);
    EXPECT_FALSE(r.has_error);
}

TEST(FileProcessorTest, SuccessfulExtractionRecordsNoSkip) {
    TempDir dir;
    dir.write_file("ok.js", "function hello() { return 1; }\n");

    Config cfg = make_default_config();
    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;

    BoundedQueue<FileTask> task_queue(10);
    BoundedQueue<ProcessedFile> result_queue(10);

    FileTask t;
    t.path = (dir.path() / "ok.js").string();
    t.language = "javascript";
    t.size = 31;
    task_queue.push(std::move(t));
    task_queue.close();

    FileProcessor processor(cfg, file_service, &trigram_idx);
    processor.process(task_queue, result_queue, 1);

    ProcessedFile r;
    ASSERT_TRUE(result_queue.pop(r));
    EXPECT_EQ(r.parse_skip_reason, ParseSkipReason::None);
    EXPECT_FALSE(r.symbols.empty());
}

TEST(FileProcessorTest, SvelteFileParsesScriptAndSynthesizesComponent) {
    TempDir dir;
    dir.write_file("Counter.svelte",
                   "<script>\n"
                   "export let start = 0;\n"
                   "function increment() { return start + 1; }\n"
                   "</script>\n"
                   "<button on:click={increment}>+1</button>\n");

    Config cfg = make_default_config();
    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;

    BoundedQueue<FileTask> task_queue(10);
    BoundedQueue<ProcessedFile> result_queue(10);

    FileTask t;
    t.path = (dir.path() / "Counter.svelte").string();
    t.language = "svelte";
    t.size = 120;
    task_queue.push(std::move(t));
    task_queue.close();

    FileProcessor processor(cfg, file_service, &trigram_idx);
    processor.process(task_queue, result_queue, 1);

    ProcessedFile r;
    ASSERT_TRUE(result_queue.pop(r));
    EXPECT_EQ(r.parse_skip_reason, ParseSkipReason::None);

    bool saw_component = false;
    bool saw_increment = false;
    for (const auto& s : r.symbols) {
        if (s.name == "Counter" && s.type == SymbolType::Class) {
            saw_component = true;
        }
        if (s.name == "increment" && s.type == SymbolType::Function) {
            saw_increment = true;
            EXPECT_EQ(s.line, 3);  // position in the original .svelte file
        }
    }
    EXPECT_TRUE(saw_component);
    EXPECT_TRUE(saw_increment);
    // Index-aligned metadata invariant holds for the appended component.
    EXPECT_EQ(r.symbols.size(), r.symbol_metadata.size());
}

// ---------------------------------------------------------------------------
// Generated-artifact awareness: manifest-derived and default excludes
// ---------------------------------------------------------------------------

TEST(GeneratedArtifactsTest, TsconfigOutDirBecomesExclude) {
    TempDir dir;
    dir.write_file("tsconfig.json",
                   R"({"compilerOptions": {"outDir": "lib-output"}})");
    auto globs = derive_generated_excludes(dir.path().string());
    ASSERT_EQ(globs.size(), 1u);
    EXPECT_EQ(globs[0], "lib-output/**");
}

TEST(GeneratedArtifactsTest, DefaultCoveredDirsContributeNothing) {
    TempDir dir;
    // dist is already in the static default excludes; vendor likewise.
    dir.write_file("tsconfig.json",
                   R"({"compilerOptions": {"outDir": "./dist"}})");
    dir.write_file("composer.json",
                   R"({"config": {"vendor-dir": "vendor"}})");
    EXPECT_TRUE(derive_generated_excludes(dir.path().string()).empty());
}

TEST(GeneratedArtifactsTest, ComposerCustomVendorDirBecomesExclude) {
    TempDir dir;
    dir.write_file("composer.json",
                   R"({"config": {"vendor-dir": "third_party"}})");
    auto globs = derive_generated_excludes(dir.path().string());
    ASSERT_EQ(globs.size(), 1u);
    EXPECT_EQ(globs[0], "third_party/**");
}

TEST(GeneratedArtifactsTest, CsprojOutputPathBecomesExclude) {
    TempDir dir;
    dir.write_file("src/App/App.csproj",
                   "<Project><PropertyGroup>"
                   "<OutputPath>artifacts\\release\\</OutputPath>"
                   "</PropertyGroup></Project>");
    auto globs = derive_generated_excludes(dir.path().string());
    ASSERT_EQ(globs.size(), 1u);
    EXPECT_EQ(globs[0], "src/App/artifacts/release/**");
}

TEST(GeneratedArtifactsTest, FullyVariableOutputPathContributesNothing) {
    TempDir dir;
    // A fully-variable OutputPath truncates to the empty string; the empty
    // remainder must be rejected, not relativized into the project's own
    // directory (which would silently exclude the whole project).
    dir.write_file("src/App/App.csproj",
                   "<Project><PropertyGroup>"
                   "<OutputPath>$(BaseOutputPath)</OutputPath>"
                   "<BaseOutputPath>$(Configuration)\\bin\\</BaseOutputPath>"
                   "</PropertyGroup></Project>");
    EXPECT_TRUE(derive_generated_excludes(dir.path().string()).empty());
}

TEST(GeneratedArtifactsTest, VariableSuffixKeepsLiteralPrefix) {
    TempDir dir;
    dir.write_file("src/App/App.csproj",
                   "<Project><PropertyGroup>"
                   "<OutputPath>artifacts\\$(Configuration)\\</OutputPath>"
                   "</PropertyGroup></Project>");
    auto globs = derive_generated_excludes(dir.path().string());
    ASSERT_EQ(globs.size(), 1u);
    EXPECT_EQ(globs[0], "src/App/artifacts/**");
}

TEST(GeneratedArtifactsTest, MalformedManifestsAreIgnored) {
    TempDir dir;
    dir.write_file("tsconfig.json", "{not json at all");
    dir.write_file("composer.json", "[]");
    EXPECT_TRUE(derive_generated_excludes(dir.path().string()).empty());
}

TEST(GeneratedArtifactsTest, UnresolvableSymlinksAreSkipped) {
    TempDir dir;
    dir.write_file("src/App/App.csproj",
                   "<Project><PropertyGroup>"
                   "<OutputPath>artifacts</OutputPath>"
                   "</PropertyGroup></Project>");
    std::error_code ec;
    std::filesystem::create_symlink("loop", dir.path() / "loop", ec);
    if (ec) GTEST_SKIP() << "symlinks unavailable: " << ec.message();
    // The project-file check follows the link too.
    std::filesystem::create_symlink("Loop.csproj",
                                    dir.path() / "src" / "Loop.csproj");
    std::filesystem::create_symlink("nowhere", dir.path() / "dangling");

    std::vector<std::string> globs;
    ASSERT_NO_THROW(globs = derive_generated_excludes(dir.path().string()));
    ASSERT_EQ(globs.size(), 1u);
    EXPECT_EQ(globs[0], "src/App/artifacts/**");

    // The whole scan, as the server's startup build runs it.
    dir.write_file("main.go", "package main\n");
    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    std::vector<FileTask> tasks;
    ASSERT_NO_THROW(tasks = FileScanner(cfg).scan().tasks);
    EXPECT_TRUE(std::any_of(tasks.begin(), tasks.end(), [](const FileTask& t) {
        return t.path.ends_with("main.go");
    }));
}

TEST(FileScannerTest, DefaultExcludesDropLockfilesAndCompiledDirs) {
    TempDir dir;
    dir.write_file("main.go", "package main\n");
    dir.write_file("pnpm-lock.yaml", "lockfileVersion: 9\n");
    dir.write_file("src/compiled/bundle.js", "var a=1;\n");
    dir.write_file("app.js.map", "{}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    auto tasks = FileScanner(cfg).scan().tasks;
    ASSERT_EQ(tasks.size(), 1u);
    EXPECT_NE(tasks[0].path.find("main.go"), std::string::npos);
}

TEST(FileScannerTest, ManifestOutDirIsExcludedFromScan) {
    TempDir dir;
    dir.write_file("tsconfig.json",
                   R"({"compilerOptions": {"outDir": "lib-output"}})");
    dir.write_file("src/index.ts", "export const x = 1;\n");
    dir.write_file("lib-output/index.js", "var x = 1;\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    auto tasks = FileScanner(cfg).scan().tasks;
    // tsconfig.json itself + src/index.ts; lib-output/** excluded.
    for (const auto& t : tasks) {
        EXPECT_EQ(t.path.find("lib-output"), std::string::npos) << t.path;
    }
    EXPECT_EQ(tasks.size(), 2u);
}

// ---------------------------------------------------------------------------
// FileScanner corpus budget (index.max_total_size_mb / max_file_count /
// overflow_policy)
// ---------------------------------------------------------------------------

TEST(FileScannerBudgetTest, WithinBudgetReportsNoSkips) {
    TempDir dir;
    dir.write_file("a.go", "package a\n");
    dir.write_file("b.go", "package b\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();

    auto result = FileScanner(cfg).scan();
    EXPECT_TRUE(result.error.empty());
    EXPECT_EQ(result.skipped_files, 0);
    EXPECT_EQ(result.tasks.size(), 2u);
}

TEST(FileScannerBudgetTest, ReducedPolicyTruncatesAtFileCount) {
    TempDir dir;
    for (int i = 0; i < 6; ++i) {
        dir.write_file("f" + std::to_string(i) + ".go", "package f\n");
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.index.max_file_count = 4;

    auto result = FileScanner(cfg).scan();
    EXPECT_TRUE(result.error.empty());
    EXPECT_EQ(result.tasks.size(), 4u);
    EXPECT_EQ(result.skipped_files, 2);
    EXPECT_GT(result.skipped_bytes, 0);
}

TEST(FileScannerBudgetTest, ReducedPolicySpendsBudgetOnHighPriorityFirst) {
    TempDir dir;
    dir.write_file("code.go", "package main\n");   // priority 10
    dir.write_file("notes.md", "# readme\n");      // priority 5

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.index.max_file_count = 1;

    auto result = FileScanner(cfg).scan();
    ASSERT_EQ(result.tasks.size(), 1u);
    EXPECT_NE(result.tasks[0].path.find("code.go"), std::string::npos);
    EXPECT_EQ(result.skipped_files, 1);
}

TEST(FileScannerBudgetTest, RejectPolicyReturnsErrorAndNoTasks) {
    TempDir dir;
    for (int i = 0; i < 3; ++i) {
        dir.write_file("f" + std::to_string(i) + ".go", "package f\n");
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.index.max_file_count = 2;
    cfg.index.overflow_policy = "reject";

    auto result = FileScanner(cfg).scan();
    EXPECT_FALSE(result.error.empty());
    EXPECT_TRUE(result.tasks.empty());
    EXPECT_NE(result.error.find("max_file_count"), std::string::npos);
}

TEST(FileScannerBudgetTest, ApplyBudgetFalseBypassesLimits) {
    TempDir dir;
    for (int i = 0; i < 6; ++i) {
        dir.write_file("f" + std::to_string(i) + ".go", "package f\n");
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.index.max_file_count = 2;
    cfg.index.overflow_policy = "reject";

    auto result = FileScanner(cfg).scan(/*apply_budget=*/false);
    EXPECT_TRUE(result.error.empty());
    EXPECT_EQ(result.tasks.size(), 6u);
}

TEST(FileScannerBudgetTest, ByteBudgetCutsBeforeOversizeTotal) {
    TempDir dir;
    // Two ~1 KB files against a 1 MB minimum-representable budget is not
    // testable via max_total_size_mb (int MB granularity), so drive the
    // byte budget with file count parity: 1 MB budget, one file over it.
    std::string big(600 * 1024, 'x');
    big += "\n";
    dir.write_file("a.go", big);
    dir.write_file("b.go", big);

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.index.max_total_size_mb = 1;

    auto result = FileScanner(cfg).scan();
    EXPECT_TRUE(result.error.empty());
    EXPECT_EQ(result.tasks.size(), 1u);
    EXPECT_EQ(result.skipped_files, 1);
}

// Contract pinned: a per-file batch-load failure is surfaced on the run, which
// still completes and integrates the surviving files — the run reports
// incomplete (populated load-channel error list), NOT unqualified success.
// The failure is carried by the FileService::batch_load_from_disk reporting
// channel (operation "load"), NOT by the worker's redundant re-open
// (operation "loading"). Pre-fix (commit a9bf1ac) the batch channel is never
// read, so no operation=="load" error appears and the load failure is dropped
// at the point it is first detected.
TEST(PipelineLoadFailureTest, UnreadableFileSurfacedOnBatchLoadChannel) {
#ifdef _WIN32
    GTEST_SKIP() << "perms::none does not make a file unreadable on Windows";
#else
    if (geteuid() == 0) GTEST_SKIP() << "running as root, chmod 000 not enforced";
#endif
    TempDir dir;
    dir.write_file("good.go", "package main\nfunc main() {}\n");
    dir.write_file("bad.go", "package secret\nfunc Hide() {}\n");
    std::error_code ec;
    std::filesystem::permissions(dir.path() / "bad.go",
                                 std::filesystem::perms::none,
                                 std::filesystem::perm_options::replace, ec);
    ASSERT_FALSE(ec) << ec.message();
    const std::string bad_path = (dir.path() / "bad.go").string();

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;
    ReferenceTracker ref_tracker;
    PostingsIndex postings_idx;
    Pipeline pipeline(cfg, file_service, &trigram_idx, &ref_tracker, &postings_idx);
    pipeline.run();

    // Surfaced in progress: an error on the load channel, naming the path.
    auto p = pipeline.get_progress();
    bool load_channel = false;
    for (const auto& e : p.errors) {
        if (e.file_path == bad_path && e.operation == "load") {
            load_channel = true;
            EXPECT_FALSE(e.message.empty());  // carries the reason
        }
    }
    EXPECT_TRUE(load_channel)
        << "a batch-load open failure must be reported on the load channel "
           "(operation=load) with the offending path; the pre-fix pipeline "
           "drops this channel and only the worker re-open (op=loading) fires";

    // Also surfaced in the return value: load_failures() carries the path and
    // reason so a caller can tell WHICH file failed and WHY.
    bool return_value = false;
    for (const auto& e : pipeline.load_failures()) {
        if (e.file_path == bad_path && !e.message.empty()) return_value = true;
    }
    EXPECT_TRUE(return_value)
        << "the offending path + reason must be readable from the run's "
           "return value (load_failures()), not only from progress";
}

// Negative control: a fully readable corpus records no load-channel failure,
// so the surfacing above is not a dummy/always-on error.
TEST(PipelineLoadFailureTest, ReadableCorpusHasNoLoadFailures) {
    TempDir dir;
    dir.write_file("a.go", "package a\nfunc A() {}\n");
    dir.write_file("b.py", "def b():\n    pass\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    auto store = std::make_shared<FileContentStore>();
    auto file_service = std::make_shared<FileService>(store);
    TrigramIndex trigram_idx;
    ReferenceTracker ref_tracker;
    PostingsIndex postings_idx;
    Pipeline pipeline(cfg, file_service, &trigram_idx, &ref_tracker, &postings_idx);
    pipeline.run();

    for (const auto& e : pipeline.get_progress().errors)
        EXPECT_NE(e.operation, "load") << "no load failure expected: " << e.message;
    EXPECT_TRUE(pipeline.load_failures().empty());
}

// ---------------------------------------------------------------------------
// ReorderFileBuffer: bounded in-order release. The old drain loop held the
// WHOLE corpus's ProcessedFile payloads and sorted them, so peak transient
// memory was proportional to the corpus and the integrator idled through the
// entire parse phase. The reorder buffer releases the contiguous ascending
// prefix as soon as the next expected file_id arrives.
// ---------------------------------------------------------------------------

TEST(ReorderFileBufferTest, RandomizedArrivalReleasesAscending) {
    // The whole point: a per-file pseudo-random completion order (the delay
    // model of the worker pool) must still drain in exact file_id order.
    std::vector<uint32_t> ids(500);
    std::iota(ids.begin(), ids.end(), 1);
    std::mt19937 rng(0xC0FFEE);
    std::shuffle(ids.begin(), ids.end(), rng);

    std::vector<uint32_t> released;
    ReorderFileBuffer reorder([&](ProcessedFile&& pf) {
        released.push_back(pf.file_id);
    });
    for (uint32_t id : ids) {
        ProcessedFile pf;
        pf.file_id = id;
        reorder.push(std::move(pf));
    }
    reorder.close();

    ASSERT_EQ(released.size(), 500u);
    for (uint32_t i = 0; i < 500; ++i) {
        EXPECT_EQ(released[i], i + 1)
            << "release order not ascending at index " << i;
    }
}

TEST(ReorderFileBufferTest, BoundedPrefixUnderSlidingWindowArrival) {
    // A realistic worker pool completes files within a small window of the
    // dispatch order, so the reorder buffer should hold only ~that window,
    // not the whole corpus. Build a genuinely bounded-window permutation:
    // key = id + uniform(0, W), arrival order = ascending key, so no id
    // lands more than W ranks from its sorted position (adjacent-swap
    // shuffles cascade and are NOT bounded).
    constexpr uint32_t kFiles = 2000;
    constexpr uint32_t kJitter = 8;
    std::mt19937 rng(7);
    std::uniform_int_distribution<uint32_t> jitter(0, kJitter);

    std::vector<std::pair<uint32_t, uint32_t>> keyed(kFiles);
    for (uint32_t i = 0; i < kFiles; ++i) {
        keyed[i] = {i + 1, (i + 1) + jitter(rng)};
    }
    std::sort(keyed.begin(), keyed.end(),
              [](const auto& a, const auto& b) { return a.second < b.second; });

    size_t peak_held = 0;
    ReorderFileBuffer reorder([&](ProcessedFile&&) {});
    for (const auto& [id, key] : keyed) {
        ProcessedFile pf;
        pf.file_id = id;
        reorder.push(std::move(pf));
        peak_held = std::max(peak_held, reorder.held());
    }
    reorder.close();
    EXPECT_LT(peak_held, kJitter * 4u)
        << "reorder window grew far past the arrival jitter";
}

TEST(ReorderFileBufferTest, NoteMissingAdvancesPastGapThenFlushesRest) {
    // file_id 2 errors out (never buffered): note_missing lets 3 release
    // contiguously. file_id 4 never appears at all until close() flushes it.
    std::vector<uint32_t> released;
    ReorderFileBuffer reorder([&](ProcessedFile&& pf) {
        released.push_back(pf.file_id);
    });
    auto push = [&](uint32_t id) {
        ProcessedFile pf;
        pf.file_id = id;
        reorder.push(std::move(pf));
    };
    push(1);            // releases 1
    push(3);            // held: 2 not yet seen
    reorder.note_missing(2);  // 2 errored -> releases 3
    push(5);
    push(6);
    reorder.close();    // flushes 5,6 (4 never arrived) ascending

    EXPECT_EQ(released, (std::vector<uint32_t>{1, 3, 5, 6}));
}

TEST(PipelineTest, IntegrationOrderIsFileIdOrderUnderParallelParse) {
    // End-to-end acceptance: a 500-file synthetic corpus parsed by a worker
    // pool (completion order is scheduling-random per file) must integrate —
    // and therefore assign symbol ids — in file_id order. Monotonicity of
    // symbol id with file id across every symbol proves the reorder buffer
    // released to the integrator strictly ascending, the identical order the
    // old whole-corpus drain+sort produced. MasterIndex drives the full
    // flow so the symbol name index is built and queryable.
    constexpr int kFiles = 500;
    TempDir dir;
    for (int i = 0; i < kFiles; ++i) {
        std::string name = "f" + std::to_string(i);
        std::string src = "package " + name +
                          "\nfunc Fn" + std::to_string(i) + "() int { return " +
                          std::to_string(i) + " }\n";
        dir.write_file(name + ".go", src);
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.performance.parallel_file_workers = 8;

    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(dir.path().string()))
        << "index_directory failed for the 500-file synthetic corpus";

    auto snap = index.ref_tracker().pin();
    ASSERT_NE(snap, nullptr);

    // Collect (file_id, symbol_id) for each file's one unique-named symbol.
    std::vector<std::pair<uint32_t, SymbolID>> got;
    got.reserve(kFiles);
    for (int i = 0; i < kFiles; ++i) {
        auto h = snap->find_symbol_by_name("Fn" + std::to_string(i));
        ASSERT_NE(h, nullptr) << "Fn" << i << " not indexed";
        got.emplace_back(h->symbol.file_id, h->id);
    }

    // Integration order == file_id order iff, sorted by file_id, the symbol
    // ids are strictly increasing (ids are handed out in integrate() order).
    std::sort(got.begin(), got.end());
    for (size_t n = 1; n < got.size(); ++n) {
        ASSERT_NE(got[n].first, got[n - 1].first)
            << "two files share a file_id at index " << n;
        EXPECT_GT(got[n].second, got[n - 1].second)
            << "file_id " << got[n].first << " symbol id is below the prior "
               "file's: integration ran out of file_id order";
    }
}

// ---------------------------------------------------------------------------
// Progress: the scan count must be observable while the scan phase is still
// live. set_total() used to flip is_scanning=0 immediately (pipeline.cpp
// calls it before the producer loads a single file), so /status showed a
// dead "indexing" state with files_scanned stuck at 0 for all of discovery.
// ---------------------------------------------------------------------------

TEST(ProgressTrackerTest, ScannedCountVisibleWhileIsScanningStillTrue) {
    ProgressTracker tracker;
    tracker.increment_scanned();
    tracker.increment_scanned();
    auto p = tracker.get_progress();
    EXPECT_TRUE(p.is_scanning)
        << "set_total must not end the scan phase before any file is processed";
    EXPECT_EQ(p.files_scanned, 2)
        << "scan count must be live during discovery, not 0 until processing";
    // First processed file is what ends the scanning phase.
    tracker.increment_processed("x.go");
    EXPECT_FALSE(tracker.get_progress().is_scanning);
    EXPECT_EQ(tracker.get_progress().files_scanned, 2)
        << "ending the scan phase must not erase the count it accumulated";
}

}  // namespace
}  // namespace lci
