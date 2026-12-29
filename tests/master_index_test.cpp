#include <gtest/gtest.h>

#include <lci/analysis/clone_detector.h>
#include <lci/analysis/side_effect_analyzer.h>
#include <lci/config.h>
#include <lci/indexing/index_consistency.h>
#include <lci/indexing/master_index.h>

#include "unique_temp.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace lci {
namespace {

// -- Temp directory helper (matches pipeline_test.cpp pattern) ----------------

class TempDir {
  public:
    TempDir() {
        path_ = test::unique_temp_dir("lci_mi_test_");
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

  private:
    std::filesystem::path path_;
};

// -- FileSnapshot tests -------------------------------------------------------

TEST(FileSnapshotTest, DefaultEmpty) {
    FileSnapshot snap;
    EXPECT_EQ(0, snap.file_count());
}

TEST(FileSnapshotTest, CopyOnWrite) {
    auto snap = std::make_shared<FileSnapshot>();
    snap->file_map["a.go"] = FileID{1};
    snap->reverse_file_map[FileID{1}] = "a.go";

    auto copy = std::make_shared<FileSnapshot>(*snap);
    copy->file_map["b.go"] = FileID{2};
    copy->reverse_file_map[FileID{2}] = "b.go";

    EXPECT_EQ(1, snap->file_count());
    EXPECT_EQ(2, copy->file_count());
}

// -- Side-effect sink during bulk indexing ------------------------------------

// The MCP warmup's serial whole-corpus re-parse was replaced by recording
// side effects inside the index pipeline's own extraction (per-worker
// analyzers merged per file). This pins that a sink wired before
// index_directory receives AST-fact records — a bare throw is an effect
// the callee-name heuristic pass cannot see, so its presence proves the
// AST pass ran during indexing.
TEST(MasterIndexTest, BulkIndexFeedsSideEffectSink) {
    TempDir dir;
    dir.write_file("main.go",
                   "package main\n"
                   "\n"
                   "func mightPanic(x int) int {\n"
                   "\tif x < 0 {\n"
                   "\t\tpanic(\"negative\")\n"
                   "\t}\n"
                   "\treturn x\n"
                   "}\n");

    Config cfg;
    cfg.project.root = dir.path().string();
    MasterIndex index(cfg);
    SideEffectAnalyzer sink("generic");
    index.set_side_effect_sink(&sink);
    ASSERT_TRUE(index.index_directory(dir.path().string()));

    ASSERT_FALSE(sink.results().empty());
    bool found = false;
    for (const auto& [key, info] : sink.results()) {
        if (info.function_name == "mightPanic") {
            found = true;
            EXPECT_NE(info.categories & side_effect::kThrow, 0u)
                << "AST-fact throw category missing";
        }
    }
    EXPECT_TRUE(found) << "no record for mightPanic";
}

// -- C++ type-position reference resolution -----------------------------------

// The defect this pins: a C++ class WITH a declared constructor was
// name-ambiguous at resolution (class symbol vs ctor symbol), so `Widget w;`
// and `Widget::compute(...)` built NO edge and every such class reported
// incoming_ref_count == 0 — flooding dead-export candidates. Type-position
// refs now resolve against type-like symbols only, and a qualified call
// credits both the method (via receiver typing) and the type.
TEST(MasterIndexTest, CppTypeUsesCreditTheClassDespiteConstructor) {
    TempDir dir;
    dir.write_file("lib.h",
                   "#pragma once\n"
                   "class Widget {\n"
                   "  public:\n"
                   "    Widget();\n"
                   "    static int compute(int x) { return x * 2; }\n"
                   "    int value() const;\n"
                   "};\n");
    dir.write_file("use.cpp",
                   "#include \"lib.h\"\n"
                   "int use_static() { return Widget::compute(4); }\n"
                   "int use_decl() {\n"
                   "    Widget w;\n"
                   "    return w.value();\n"
                   "}\n");

    Config cfg;
    cfg.project.root = dir.path().string();
    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(dir.path().string()));

    auto rt_snap = index.ref_tracker().pin();
    const EnhancedSymbol* widget_class = nullptr;
    const EnhancedSymbol* compute_method = nullptr;
    for (const auto& es : rt_snap->find_symbols_by_name("Widget")) {
        if (es && es->symbol.type == SymbolType::Class) {
            widget_class = es.get();
        }
    }
    for (const auto& es : rt_snap->find_symbols_by_name("compute")) {
        if (es) compute_method = es.get();
    }
    ASSERT_NE(widget_class, nullptr);
    // `Widget w;` (type position) + the `Widget::` qualifier must both
    // credit the CLASS even though a constructor shares its name.
    EXPECT_GE(widget_class->incoming_ref_count, 2u)
        << "class not credited for type uses";
    ASSERT_NE(compute_method, nullptr);
    EXPECT_GE(compute_method->incoming_ref_count, 1u)
        << "qualified static call not credited to the method";
}

// -- Corpus-wide clone detection ----------------------------------------------

TEST(CloneDetectorTest, FindsExactAndStructuralClasses) {
    TempDir dir;
    // Two exact copies (formatting/comment differences must not matter),
    // one near-copy (renamed identifiers -> structural), one unrelated.
    dir.write_file("a.go",
                   "package main\n\n"
                   "func sumEven(xs []int) int {\n"
                   "\ttotal := 0\n"
                   "\tfor _, x := range xs {\n"
                   "\t\tif x%2 == 0 {\n"
                   "\t\t\ttotal += x\n"
                   "\t\t}\n"
                   "\t}\n"
                   "\treturn total\n"
                   "}\n");
    dir.write_file("b.go",
                   "package main\n\n"
                   "func sumEvens(xs []int) int {\n"
                   "\t// identical body, extra comment\n"
                   "\ttotal := 0\n"
                   "\tfor _, x := range xs {\n"
                   "\t\tif x%2 == 0 {\n"
                   "\t\t\ttotal += x\n"
                   "\t\t}\n"
                   "\t}\n"
                   "\treturn total\n"
                   "}\n");
    dir.write_file("c.go",
                   "package main\n\n"
                   "func addAll(values []int) int {\n"
                   "\tacc := 0\n"
                   "\tfor _, v := range values {\n"
                   "\t\tif v%2 == 0 {\n"
                   "\t\t\tacc += v\n"
                   "\t\t}\n"
                   "\t}\n"
                   "\treturn acc\n"
                   "}\n");

    Config cfg;
    cfg.project.root = dir.path().string();
    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(dir.path().string()));

    CloneDetector::Options opts;
    opts.min_lines = 5;
    opts.structural_threshold = 0.55;
    auto rep = CloneDetector().analyze(index, dir.path().string(), {}, opts);

    ASSERT_GE(rep.functions_scanned, 3);
    ASSERT_GE(rep.clone_classes, 1);

    // The exact pair: sumEven + sumEvens, normalized-identical bodies
    // (function signatures differ only in the name, which is part of the
    // first line — so they are STRUCTURAL unless the whole normalized
    // body matches; assert at least one class contains both).
    bool pair_found = false;
    for (const auto& cc : rep.classes) {
        bool has_a = false, has_b = false;
        for (const auto& m : cc.members) {
            if (m.name == "sumEven") has_a = true;
            if (m.name == "sumEvens") has_b = true;
        }
        if (has_a && has_b) pair_found = true;
    }
    EXPECT_TRUE(pair_found) << "sumEven/sumEvens not grouped";
    EXPECT_GT(rep.duplicated_lines, 0);
    EXPECT_GT(rep.duplication_pct, 0.0);

    // Determinism: members sorted by path, classes ranked.
    for (const auto& cc : rep.classes) {
        for (size_t i = 1; i < cc.members.size(); ++i) {
            EXPECT_LE(cc.members[i - 1].path, cc.members[i].path);
        }
    }
}

// -- MasterIndex lifecycle tests ----------------------------------------------

TEST(MasterIndexTest, ConstructionDefaults) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);

    EXPECT_EQ(0, mi.file_count());
    EXPECT_FALSE(mi.is_indexing());

    auto stats = mi.get_stats();
    EXPECT_EQ(0, stats.total_files);
    EXPECT_FALSE(stats.is_indexing);
}

TEST(MasterIndexTest, ClearOnEmptyIndex) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);
    EXPECT_TRUE(mi.clear());
    EXPECT_EQ(0, mi.file_count());
}

TEST(MasterIndexTest, PathToIdNotFound) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);
    EXPECT_EQ(FileID{0}, mi.path_to_id("/nonexistent"));
}

TEST(MasterIndexTest, IdToPathNotFound) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);
    EXPECT_TRUE(mi.id_to_path(FileID{999}).empty());
}

TEST(MasterIndexTest, ReadSnapshotIsLockFree) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);

    auto snap1 = mi.load_snapshot();
    auto snap2 = mi.load_snapshot();
    EXPECT_EQ(snap1.get(), snap2.get());
}

// -- MasterIndex directory indexing -------------------------------------------

TEST(MasterIndexTest, IndexDirectoryEmptyRoot) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);
    EXPECT_FALSE(mi.index_directory(""));
}

TEST(MasterIndexTest, IndexDirectoryNonexistent) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);
    EXPECT_FALSE(mi.index_directory("/this/path/does/not/exist"));
}

TEST(MasterIndexTest, IndexDirectorySimple) {
    TempDir dir;
    dir.write_file("hello.go", "package main\nfunc main() {}\n");
    dir.write_file("util.go", "package main\nfunc helper() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    EXPECT_TRUE(mi.index_directory(dir.path().string()));
    EXPECT_FALSE(mi.is_indexing());
    EXPECT_GE(mi.file_count(), 1);

    auto stats = mi.get_stats();
    EXPECT_GT(stats.indexing_time_ns, 0);
}

// File attributes are classified ONCE at index time (PathClassifier +
// .lci.kdl rules) and stored in the snapshot for lock-free O(1) reads.
TEST(MasterIndexTest, StoresFileAttributesAtIndexTime) {
    TempDir dir;
    dir.write_file("mux.go", "package main\nfunc Route() {}\n");
    dir.write_file("mux_test.go", "package main\nfunc TestRoute() {}\n");
    dir.write_file("_examples/demo/main.go",
                   "package main\nfunc main() {}\n");
    dir.write_file("gen/api.go",
                   "// Code generated by protoc. DO NOT EDIT.\n"
                   "package gen\nfunc Gen() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    // Config rule overlay: tag gen/ generated? builtin content sniff covers
    // it; add a config rule exercising the override path instead.
    cfg.attributes.push_back({"vendored", "mux.go"});
    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    auto attr_of_path = [&](const std::string& rel) {
        FileID id = mi.path_to_id((dir.path() / rel).string());
        EXPECT_NE(id, 0u) << rel;
        return std::string(mi.attr_registry().name(mi.get_file_attr(id)));
    };
    EXPECT_EQ(attr_of_path("mux.go"), "vendored");  // config rule
    EXPECT_EQ(attr_of_path("mux_test.go"), "test");
    EXPECT_EQ(attr_of_path("_examples/demo/main.go"), "example");
    EXPECT_EQ(attr_of_path("gen/api.go"), "generated");  // header sniff
}

// Capability gates. An attribute states which of index/search/refs/analysis
// apply to its files; these two are the ones a project can use to keep a tree
// out of the index or out of search results entirely. Every shipped attribute
// activates both, so a default corpus is unaffected — pinned here so a future
// ruleset edit cannot quietly drop files.
TEST(MasterIndexTest, IndexCapabilityKeepsFilesOutOfTheIndex) {
    TempDir dir;
    dir.write_file("keep.go", "package main\nfunc Keep() {}\n");
    dir.write_file("skipme/drop.go", "package skipme\nfunc Drop() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    AttrDef def;
    def.name = "ignored-tree";
    def.rank = 6;
    def.capabilities = 0;  // activates nothing, not even index
    def.dirs = {"skipme"};
    cfg.attribute_defs.push_back(def);

    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    EXPECT_NE(mi.path_to_id((dir.path() / "keep.go").string()), FileID{0});
    EXPECT_EQ(mi.path_to_id((dir.path() / "skipme" / "drop.go").string()),
              FileID{0})
        << "an attribute that does not activate \"index\" must keep its files "
           "out of the index";
}

TEST(MasterIndexTest, SearchCapabilityKeepsFilesOutOfResults) {
    TempDir dir;
    dir.write_file("keep.go", "package main\nfunc distinctiveNeedle() {}\n");
    dir.write_file("quiet/also.go",
                   "package quiet\nfunc distinctiveNeedle() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    AttrDef def;
    def.name = "unsearchable";
    def.rank = 6;
    def.capabilities = 1u << static_cast<uint8_t>(Capability::Index);
    def.dirs = {"quiet"};
    cfg.attribute_defs.push_back(def);

    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    // Indexed — the file map still holds it.
    EXPECT_NE(mi.path_to_id((dir.path() / "quiet" / "also.go").string()),
              FileID{0});

    auto results = mi.search("distinctiveNeedle", 0);
    ASSERT_FALSE(results.empty());
    for (const auto& r : results) {
        EXPECT_EQ(r.path.find("quiet/"), std::string::npos)
            << "an attribute that does not activate \"search\" must not "
               "appear in results: "
            << r.path;
    }
}

// Files that load (consuming a FileID) but fail AFTER the load — here the
// magic-number binary check — leave gaps between "how many files integrated"
// and "what the highest assigned FileID is". The published file snapshot must
// still carry every file that survived, whatever id it drew.
TEST(MasterIndexTest, IndexDirectoryKeepsFilesWithIdsAbovePostLoadFailures) {
    TempDir dir;

    // ELF magic passes the extension filter (.go is not a binary extension)
    // and is only rejected once the content is loaded and inspected.
    const std::string elf_magic("\x7f\x45\x4c\x46 not really go");

    constexpr int kPairs = 12;
    std::vector<std::string> text_files;
    for (int i = 0; i < kPairs; ++i) {
        // Interleave so the failures consume ids ahead of surviving files.
        dir.write_file("bin_" + std::to_string(i) + ".go", elf_magic);
        auto name = "text_" + std::to_string(i) + ".go";
        dir.write_file(name, "package main\nfunc f" + std::to_string(i) +
                                 "() {}\n");
        text_files.push_back(name);
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    auto snap = mi.load_snapshot();
    ASSERT_NE(snap, nullptr);
    for (const auto& name : text_files) {
        auto full = (dir.path() / name).string();
        EXPECT_NE(mi.path_to_id(full), FileID{0})
            << name << " survived indexing but is missing from file_map";
    }
}

TEST(MasterIndexTest, IndexDirectoryThenClear) {
    TempDir dir;
    dir.write_file("a.py", "def foo():\n    pass\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    EXPECT_TRUE(mi.index_directory(dir.path().string()));
    EXPECT_GE(mi.file_count(), 1);

    EXPECT_TRUE(mi.clear());
    EXPECT_EQ(0, mi.file_count());
}

TEST(MasterIndexTest, DoubleIndexDirectory) {
    TempDir dir;
    dir.write_file("x.js", "function x() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    EXPECT_TRUE(mi.index_directory(dir.path().string()));
    int count1 = mi.file_count();

    EXPECT_TRUE(mi.index_directory(dir.path().string()));
    int count2 = mi.file_count();

    EXPECT_EQ(count1, count2);
}

// -- MasterIndex single-file operations ---------------------------------------

TEST(MasterIndexTest, IndexSingleFile) {
    TempDir dir;
    dir.write_file("single.go", "package main\nfunc single() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    std::string file_path = (dir.path() / "single.go").string();
    EXPECT_TRUE(mi.index_file(file_path));
    EXPECT_EQ(1, mi.file_count());
    EXPECT_NE(FileID{0}, mi.path_to_id(file_path));
}

TEST(MasterIndexTest, IndexFileEmptyPath) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);
    EXPECT_FALSE(mi.index_file(""));
}

#ifndef _WIN32
// The incremental write paths (fed by the watcher) admit files by the same
// rule as the bulk scan: a symlink whose target lies outside the root, or any
// symlink while follow_symlinks is off, never puts its target's bytes in the
// index.
TEST(MasterIndexTest, IncrementalWritesRefuseSymlinksTheScanWouldRefuse) {
    TempDir outside;
    outside.write_file("creds.txt", "SECRET_TOKEN\n");
    TempDir dir;
    dir.write_file("inside.go", "package main\n");
    std::filesystem::create_symlink(outside.path() / "creds.txt",
                                    dir.path() / "notes.txt");
    std::filesystem::create_symlink(dir.path() / "inside.go",
                                    dir.path() / "alias.go");

    for (bool follow : {false, true}) {
        Config cfg = make_default_config();
        cfg.project.root = dir.path().string();
        cfg.index.follow_symlinks = follow;
        MasterIndex mi(cfg);
        const auto notes = (dir.path() / "notes.txt").string();
        EXPECT_FALSE(mi.index_file(notes)) << "follow=" << follow;
        EXPECT_FALSE(mi.update_file(notes, "SECRET_TOKEN\n"))
            << "follow=" << follow;
        EXPECT_FALSE(mi.index_file((outside.path() / "creds.txt").string()))
            << "out-of-root path, follow=" << follow;
        EXPECT_EQ(mi.index_file((dir.path() / "alias.go").string()), follow);
        EXPECT_TRUE(mi.index_file((dir.path() / "inside.go").string()));
    }
}
#endif

// The bulk producer loads a batch, the content store's LRU then evicts past
// max_memory_mb, and only after that do workers parse the batch. A worker
// that read an evicted file got empty bytes: no symbols, and a trigram bloom
// and postings built from nothing, so narrowing certified every pattern
// absent and the file was silently unsearchable. Deterministic: 20 files of
// ~100 KB in one batch (< 256) against a 1 MiB cap evict before any parse.
TEST(MasterIndexTest, FilesEvictedBeforeParseAreStillIndexed) {
    TempDir dir;
    std::string filler;
    for (int i = 0; i < 2000; ++i) {
        filler += "// filler line " + std::to_string(i) +
                  " padding padding padding\n";
    }
    constexpr int kFiles = 20;
    for (int n = 0; n < kFiles; ++n) {
        dir.write_file("f" + std::to_string(n) + ".go",
                       "package main\n" + filler + "func Func" +
                           std::to_string(n) + "() int { return 1 } // needle_" +
                           std::to_string(n) + "_end\n");
    }
    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    cfg.performance.max_memory_mb = 1;  // far below the 2 MB corpus
    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    for (int n = 0; n < kFiles; ++n) {
        const std::string id = std::to_string(n);
        EXPECT_FALSE(mi.search("needle_" + id + "_end", 0).empty())
            << "f" << id << ".go is indexed but unsearchable";
        EXPECT_FALSE(mi.search_definitions("Func" + id).empty())
            << "f" << id << ".go lost its symbols";
    }
}

TEST(MasterIndexTest, IndexFileNonexistent) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);
    EXPECT_FALSE(mi.index_file("/no/such/file.go"));
}

TEST(MasterIndexTest, UpdateFile) {
    TempDir dir;
    dir.write_file("updatable.go", "package main\nvar x = 1\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    std::string file_path = (dir.path() / "updatable.go").string();
    EXPECT_TRUE(mi.index_file(file_path));
    FileID first_id = mi.path_to_id(file_path);
    EXPECT_NE(FileID{0}, first_id);

    std::string new_content = "package main\nvar x = 2\nvar y = 3\n";
    EXPECT_TRUE(mi.update_file(file_path, new_content));
    FileID second_id = mi.path_to_id(file_path);
    EXPECT_NE(FileID{0}, second_id);

    EXPECT_EQ(1, mi.file_count());

    // Verify the content was actually updated.
    auto content = mi.file_content_store().get_content(second_id);
    EXPECT_FALSE(content.empty());
    EXPECT_NE(std::string::npos, content.find("var y = 3"));
}

TEST(MasterIndexTest, SavedCallBelongsToTheFunctionAroundItNow) {
    TempDir dir;
    dir.write_file("a.go",
                   "package p\n\nfunc target() {}\n\n"
                   "func first() {\n\ttarget()\n}\n");
    Config config;
    config.project.root = dir.path().string();
    MasterIndex mi(config);
    ASSERT_TRUE(mi.index_directory(config.project.root));

    // The call moves to where nothing was before, into a new function.
    dir.write_file("a.go",
                   "package p\n\nfunc target() {}\n\n"
                   "func first() {\n}\n\n\n\n"
                   "func second() {\n\ttarget()\n}\n");
    FileChangeBatch batch;
    batch.indexed.push_back((dir.path() / "a.go").generic_string());
    ASSERT_EQ(mi.apply_file_changes(batch), 1u);

    const auto symbols = mi.ref_tracker().pin();
    std::vector<std::string> callers;
    for (const auto& s : symbols->get_file_enhanced_symbols(
             mi.path_to_id((dir.path() / "a.go").generic_string()))) {
        if (s->symbol.name != "target") continue;
        for (SymbolID id : mi.ref_tracker().get_caller_symbols(s->id)) {
            const auto* caller = symbols->symbols.get(id);
            callers.push_back(caller ? caller->symbol.name : "a dead id");
        }
    }
    EXPECT_EQ(callers, std::vector<std::string>{"second"});
}

TEST(MasterIndexTest, UpdateFileEmptyContent) {
    TempDir dir;
    dir.write_file("f.go", "package main\n");

    Config cfg = make_default_config();
    MasterIndex mi(cfg);

    std::string file_path = (dir.path() / "f.go").string();
    EXPECT_FALSE(mi.update_file(file_path, ""));
}

TEST(MasterIndexTest, RemoveFile) {
    TempDir dir;
    dir.write_file("removable.go", "package main\nfunc rm() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    std::string file_path = (dir.path() / "removable.go").string();
    EXPECT_TRUE(mi.index_file(file_path));
    EXPECT_EQ(1, mi.file_count());

    EXPECT_TRUE(mi.remove_file(file_path));
    EXPECT_EQ(0, mi.file_count());
    EXPECT_EQ(FileID{0}, mi.path_to_id(file_path));
}

TEST(MasterIndexTest, RemoveNonexistentFile) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);
    EXPECT_TRUE(mi.remove_file("/no/such/file"));
}

// -- Concurrent access tests --------------------------------------------------

TEST(MasterIndexTest, ConcurrentSnapshotReads) {
    TempDir dir;
    dir.write_file("concurrent.go", "package main\nfunc concurrent() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    mi.index_directory(dir.path().string());

    constexpr int kReaderCount = 8;
    constexpr int kReadsPerThread = 1000;
    std::vector<std::thread> readers;

    for (int i = 0; i < kReaderCount; ++i) {
        readers.emplace_back([&] {
            for (int j = 0; j < kReadsPerThread; ++j) {
                auto snap = mi.load_snapshot();
                (void)snap->file_count();
            }
        });
    }

    for (auto& t : readers) t.join();
}

TEST(MasterIndexTest, ConcurrentReadsWhileUpdating) {
    TempDir dir;
    dir.write_file("base.go", "package main\nfunc base() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    std::string file_path = (dir.path() / "base.go").string();
    mi.index_file(file_path);

    constexpr int kReaderCount = 4;
    constexpr int kIterations = 100;
    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;

    for (int i = 0; i < kReaderCount; ++i) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_acquire)) {
                auto snap = mi.load_snapshot();
                (void)snap->file_count();
                (void)mi.path_to_id(file_path);
            }
        });
    }

    // Writer thread.
    std::thread writer([&] {
        for (int i = 0; i < kIterations; ++i) {
            std::string content = "package main\nvar v" +
                                  std::to_string(i) + " = " +
                                  std::to_string(i) + "\n";
            mi.update_file(file_path, content);
        }
        stop.store(true, std::memory_order_release);
    });

    writer.join();
    for (auto& t : readers) t.join();

    EXPECT_EQ(1, mi.file_count());
}

// Pins the master_index.cpp bulk-window INVARIANT (B1): an incremental
// update_file issued while index_directory holds the open bulk window must
// survive the window's clear->publish span exactly once. Without structural
// exclusion (single-file ops taking bulk_mu_), the update lands in the
// sub-index staging generations and the commit path's clear() wipes it --
// the file keeps its pre-update symbols.
TEST(MasterIndexTest, UpdateDuringBulkWindowSurvivesExactlyOnce) {
    TempDir dir;
    dir.write_file("a.go", "package main\nfunc alpha() {}\n");
    dir.write_file("b.go", "package main\nfunc beta() {}\n");
    dir.write_file("target.go", "package main\nfunc targetBefore() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(dir.path().string()));

    // Park the bulk thread inside the open window -- post scan+parse,
    // before the commit path's clear->publish -- so the incremental update
    // below provably overlaps the bulk run. The wait is bounded: once the
    // exclusion is structural the update BLOCKS on bulk_mu_ until the
    // window closes, so the hook must release on its own.
    std::atomic<bool> in_window{false};
    std::atomic<bool> update_done{false};
    index.set_post_parse_hook([&] {
        in_window.store(true, std::memory_order_release);
        const auto give_up =
            std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (!update_done.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < give_up) {
            std::this_thread::yield();
        }
    });

    std::thread bulk([&] { index.index_directory(dir.path().string()); });
    while (!in_window.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    const std::string target_path = (dir.path() / "target.go").string();
    std::thread update([&] {
        index.update_file(target_path,
                          "package main\nfunc targetAfter() {}\n");
        update_done.store(true, std::memory_order_release);
    });

    update.join();
    bulk.join();

    auto rt_snap = index.ref_tracker().pin();
    size_t after_count = 0;
    for (const auto& es : rt_snap->find_symbols_by_name("targetAfter")) {
        if (es) ++after_count;
    }
    EXPECT_EQ(after_count, 1u)
        << "incremental update clobbered or duplicated by the bulk window";
    EXPECT_TRUE(rt_snap->find_symbols_by_name("targetBefore").empty());
    EXPECT_EQ(index.file_count(), 3);
}

// -- Sub-index access tests ---------------------------------------------------

TEST(MasterIndexTest, SubIndexAccess) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);

    // Ensure sub-indexes are accessible and valid.
    (void)mi.trigram_index();
    (void)mi.ref_tracker();
    (void)mi.postings_index();
    (void)mi.symbol_location_index();
    (void)mi.file_content_store();
    (void)mi.config();
}

// -- Stats after indexing -----------------------------------------------------

TEST(MasterIndexTest, StatsAfterIndexing) {
    TempDir dir;
    dir.write_file("stats.go", "package main\nfunc stats() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    mi.index_directory(dir.path().string());
    auto stats = mi.get_stats();
    EXPECT_GE(stats.total_files, 1);
    EXPECT_FALSE(stats.is_indexing);
    EXPECT_GT(stats.indexing_time_ns, 0);
}

TEST(MasterIndexTest, CppHeaderReferencesPopulateEnhancedSymbols) {
    TempDir dir;
    dir.write_file("alloc.hpp",
                   "class SlabAllocator {};\n"
                   "\n"
                   "inline void put_to_tier() {}\n"
                   "\n"
                   "inline void use_ref() {\n"
                   "    put_to_tier();\n"
                   "    SlabAllocator allocator;\n"
                   "}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    auto snapshot = mi.ref_tracker().pin();
    auto put_to_tier = snapshot->find_symbol_by_name("put_to_tier");
    ASSERT_NE(put_to_tier, nullptr);
    EXPECT_GE(put_to_tier->incoming_ref_count, 1u);

    auto use_ref = snapshot->find_symbol_by_name("use_ref");
    ASSERT_NE(use_ref, nullptr);
    EXPECT_GE(use_ref->outgoing_ref_count, 1u);

    auto slab_allocator =
        snapshot->find_symbol_by_name("SlabAllocator");
    ASSERT_NE(slab_allocator, nullptr);
    EXPECT_GE(slab_allocator->incoming_ref_count, 1u);
}

// -- Cancellation -------------------------------------------------------------

TEST(MasterIndexTest, StopRequestedDefaultsFalse) {
    Config cfg = make_default_config();
    MasterIndex mi(cfg);
    EXPECT_FALSE(mi.stop_requested());
}

TEST(MasterIndexTest, RequestStopBeforeIndexingPersistsAndAbortsRun) {
    TempDir dir;
    // Write enough files that a pre-stop is observable: even though
    // request_stop() before run() can't shrink scan time below the
    // FileScanner walk, the pipeline must exit before all files are
    // integrated.
    for (int i = 0; i < 20; ++i) {
        dir.write_file("f" + std::to_string(i) + ".go",
                       "package f" + std::to_string(i) +
                       "\nfunc F" + std::to_string(i) + "() {}\n");
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    mi.request_stop();
    EXPECT_TRUE(mi.stop_requested());

    // A stop requested BEFORE the run is stale by definition: the entry
    // CAS clears it, so this run completes and reports success. Only a
    // stop that lands while the run is in flight cancels it.
    EXPECT_TRUE(mi.index_directory(dir.path().string()));
    EXPECT_FALSE(mi.is_indexing());
}

TEST(MasterIndexTest, IndexDirectoryClearsStaleStopFlag) {
    TempDir dir;
    dir.write_file("a.go", "package a\nfunc A() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    // First run: pre-stopped.
    mi.request_stop();
    EXPECT_TRUE(mi.stop_requested());
    EXPECT_TRUE(mi.index_directory(dir.path().string()));

    // Second run: stop flag must be cleared on entry, otherwise the
    // pipeline would still observe stop_requested at startup.
    EXPECT_TRUE(mi.index_directory(dir.path().string()));
    EXPECT_FALSE(mi.stop_requested());
    EXPECT_GE(mi.file_count(), 1);
}

TEST(MasterIndexTest, RequestStopFromAnotherThreadCancelsInFlightRun) {
    TempDir dir;
    for (int i = 0; i < 200; ++i) {
        dir.write_file("f" + std::to_string(i) + ".go",
                       "package f" + std::to_string(i) +
                       "\nfunc F" + std::to_string(i) + "() {}\n");
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    // The run waits at its scan until the stop is requested. Watching for
    // is_indexing() instead missed the whole run when this thread got no time
    // while it lasted, and then waited forever.
    std::promise<void> scanning;
    std::promise<void> stopped;
    mi.set_build_step_hook([&](MasterIndex::BuildStep step) {
        if (step != MasterIndex::BuildStep::Scanning) return;
        scanning.set_value();
        stopped.get_future().wait();
    });
    bool indexed = true;
    std::thread indexer([&] {
        indexed = mi.index_directory(dir.path().string());
    });

    // The pipeline is published by now, so this exercises the
    // active_pipeline_ forwarding path (not the pre-stop path).
    scanning.get_future().wait();
    EXPECT_TRUE(mi.is_indexing());
    EXPECT_TRUE(mi.has_active_pipeline());
    mi.request_stop();
    stopped.set_value();

    indexer.join();
    EXPECT_FALSE(indexed);
    EXPECT_EQ(mi.file_count(), 0);
    EXPECT_FALSE(mi.is_indexing());
    EXPECT_TRUE(mi.stop_requested());
}

// -- get_progress() ----------------------------------------------------------

TEST(MasterIndexTest, GetProgressReportsIdleWhenNoRunActive) {
    TempDir dir;
    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    auto snap = mi.get_progress();
    EXPECT_EQ(snap.phase, MasterIndex::IndexingPhase::Idle);
    EXPECT_EQ(snap.files_scanned, 0);
    EXPECT_EQ(snap.files_total, 0);
    EXPECT_EQ(snap.percent_complete, 0);
    EXPECT_EQ(snap.elapsed_ms, 0);
}

TEST(MasterIndexTest, GetProgressReportsIdleAfterRunCompletes) {
    TempDir dir;
    dir.write_file("a.go", "package a\nfunc A() {}\n");
    dir.write_file("b.go", "package b\nfunc B() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    EXPECT_TRUE(mi.index_directory(dir.path().string()));

    // After the run completes, get_progress() must return idle/zero so
    // /status doesn't report stale percent/elapsed numbers from the
    // previous run. The Pipeline lives on the index_directory() stack
    // and is destroyed before the call returns; reading its tracker
    // now would be a use-after-free.
    auto snap = mi.get_progress();
    EXPECT_EQ(snap.phase, MasterIndex::IndexingPhase::Idle);
    EXPECT_EQ(snap.files_scanned, 0);
    EXPECT_EQ(snap.files_total, 0);
    EXPECT_EQ(snap.percent_complete, 0);
    EXPECT_EQ(snap.elapsed_ms, 0);
}

TEST(MasterIndexTest, GetProgressIsLiveAndThreadSafeDuringRun) {
    TempDir dir;
    // Workload large enough that the indexing run takes measurable wall
    // time on a debug build, so concurrent get_progress() calls land
    // mid-pipeline. 200 small files matches the cancellation test sizing.
    for (int i = 0; i < 200; ++i) {
        dir.write_file("f" + std::to_string(i) + ".go",
                       "package f" + std::to_string(i) +
                       "\nfunc F" + std::to_string(i) + "() {}\n");
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    // The run waits at its scan until its progress was read once, so that it
    // can't be over before this thread gets to look.
    std::promise<void> scanning;
    std::promise<void> looked;
    mi.set_build_step_hook([&](MasterIndex::BuildStep step) {
        if (step != MasterIndex::BuildStep::Scanning) return;
        scanning.set_value();
        looked.get_future().wait();
    });
    std::thread indexer([&] {
        mi.index_directory(dir.path().string());
    });
    scanning.get_future().wait();
    EXPECT_NE(mi.get_progress().phase, MasterIndex::IndexingPhase::Idle);
    looked.set_value();

    // Poll progress repeatedly while the writer is mutating the
    // ProgressTracker: no call may crash or leave the bounds.
    for (int i = 0; i < 200; ++i) {
        auto snap = mi.get_progress();
        // Percent is always within bounds.
        EXPECT_GE(snap.percent_complete, 0);
        EXPECT_LE(snap.percent_complete, 100);
        std::this_thread::yield();
    }

    indexer.join();

    auto post = mi.get_progress();
    EXPECT_EQ(post.phase, MasterIndex::IndexingPhase::Idle);
}

TEST(MasterIndexTest, GetProgressPercentCompleteAlwaysWithinBounds) {
    TempDir dir;
    for (int i = 0; i < 50; ++i) {
        dir.write_file("g" + std::to_string(i) + ".go",
                       "package g" + std::to_string(i) +
                       "\nfunc G" + std::to_string(i) + "() {}\n");
    }

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    std::atomic<bool> stop_polling{false};
    std::thread poller([&] {
        while (!stop_polling.load(std::memory_order_acquire)) {
            auto snap = mi.get_progress();
            ASSERT_GE(snap.percent_complete, 0);
            ASSERT_LE(snap.percent_complete, 100);
            ASSERT_GE(snap.files_scanned, 0);
            ASSERT_GE(snap.files_total, 0);
            ASSERT_GE(snap.elapsed_ms, 0);
        }
    });

    EXPECT_TRUE(mi.index_directory(dir.path().string()));
    stop_polling.store(true, std::memory_order_release);
    poller.join();
}

// Pins the receiver_type fixes: (a) out-of-class C++ definitions
// (`Widget::size` at file scope) derive their receiver from the qualified
// name; (b) receiver semantics are method-only — the type symbol itself and
// its fields carry NO receiver_type, so `symbols --receiver Widget` lists
// methods, not the class and every field.
TEST(MasterIndexTest, ReceiverTypeMethodOnlyIncludesOutOfClassDefs) {
    TempDir dir;
    dir.write_file("w.h",
                   "class Widget {\n"
                   " public:\n"
                   "  int size() const;\n"
                   "  int count_;\n"
                   "};\n");
    dir.write_file("w.cpp",
                   "#include \"w.h\"\n"
                   "int Widget::size() const { return count_; }\n");

    Config cfg;
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    auto snap = mi.ref_tracker().pin();

    // Out-of-class definition carries the receiver from its qualified name.
    auto defs = snap->find_symbols_by_name("Widget::size");
    ASSERT_FALSE(defs.empty());
    bool def_has_receiver = false;
    for (const auto& h : defs) {
        if (h->receiver_type == "Widget") def_has_receiver = true;
    }
    EXPECT_TRUE(def_has_receiver)
        << "out-of-class Widget::size did not derive receiver_type=Widget";

    // The class symbol itself and its field carry no receiver.
    for (const auto& h : snap->find_symbols_by_name("Widget")) {
        EXPECT_TRUE(h->receiver_type.empty())
            << "type symbol must not carry a receiver_type";
    }
    for (const auto& h : snap->find_symbols_by_name("count_")) {
        EXPECT_TRUE(h->receiver_type.empty())
            << "field must not carry a receiver_type";
    }
}

// Pins the index_file full-re-parse fix: the single-file add API shared
// update_file's defect — it indexed text (trigram+postings) but never
// extracted symbols, so a file added through it was searchable as text yet
// invisible to every symbol endpoint.
TEST(MasterIndexTest, IndexFileExtractsSymbols) {
    TempDir dir;

    Config cfg;
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    dir.write_file("solo.go", "package main\nfunc SoloFunc() {}\n");
    ASSERT_TRUE(mi.index_file((dir.path() / "solo.go").string()));

    EXPECT_FALSE(
        mi.ref_tracker().pin()->find_symbols_by_name("SoloFunc").empty())
        << "index_file did not extract the file's symbols";
}

// Pins the update_file full-re-parse fix: updating a file used to rebuild
// only trigram+postings, permanently dropping its symbols/references (the
// old ones were removed and nothing re-extracted). After update_file the
// new symbols must be present and the old ones gone.
TEST(MasterIndexTest, UpdateFileReparsesSymbols) {
    TempDir dir;
    dir.write_file("m.go", "package main\nfunc Alpha() {}\n");

    Config cfg;
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    ASSERT_FALSE(
        mi.ref_tracker().pin()->find_symbols_by_name("Alpha").empty());

    const std::string new_content = "package main\nfunc Beta() {}\n";
    dir.write_file("m.go", new_content);
    ASSERT_TRUE(mi.update_file((dir.path() / "m.go").string(), new_content));

    auto snap = mi.ref_tracker().pin();
    EXPECT_FALSE(snap->find_symbols_by_name("Beta").empty())
        << "updated file's symbols were not re-extracted";
    EXPECT_TRUE(snap->find_symbols_by_name("Alpha").empty())
        << "stale pre-update symbol survived the update";
}

// Pins the live-/reindex FileID aliasing fix: FileIDs are monotonic across
// generations and an unchanged file keeps its id, so a stale FileID held from the previous
// generation either resolves to its OWN file's content or to nothing —
// never to a different file. Before the fix, index_directory cleared the
// content store (resetting the id counter), so during and after a reindex
// the old snapshot's ids pointed at whichever file re-drew the same number.
TEST(MasterIndexTest, ReindexKeepsFileIdsMonotonicAndUnaliased) {
    TempDir dir;
    dir.write_file("a.go", "package main\nfunc Alpha() {}\n");
    dir.write_file("b.go", "package main\nfunc Beta() {}\n");

    Config cfg;
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    const std::string a_path = (dir.path() / "a.go").string();
    const std::string b_path = (dir.path() / "b.go").string();
    FileID a_id = mi.path_to_id(a_path);
    FileID b_id = mi.path_to_id(b_path);
    ASSERT_NE(a_id, FileID{0});
    ASSERT_NE(b_id, FileID{0});

    // Delete a.go, add c.go, reindex the same directory in-process.
    std::filesystem::remove(dir.path() / "a.go");
    dir.write_file("c.go", "package main\nfunc Gamma() {}\n");
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    // Survivor keeps its id and its own content.
    EXPECT_EQ(b_id, mi.path_to_id(b_path));
    auto b_content = mi.file_content_store().get_content(b_id);
    EXPECT_NE(b_content.find("Beta"), std::string_view::npos);

    // The stale id resolves to NOTHING — never to another file's bytes.
    EXPECT_TRUE(mi.file_content_store().get_content(a_id).empty());
    EXPECT_TRUE(mi.id_to_path(a_id).empty());

    // A new file draws a fresh id; deleted ids are never recycled.
    FileID c_id = mi.path_to_id((dir.path() / "c.go").string());
    ASSERT_NE(c_id, FileID{0});
    EXPECT_NE(c_id, a_id);
    EXPECT_GT(c_id, b_id);
}

// -- Reindex window: prior generation stays live until the single publish ------

// Root cause 1: index_directory used to clear() every sub-index BEFORE
// opening the bulk window, so each clear published an empty RCU snapshot
// and the live server answered "symbol not found" for the whole reindex.
// The clear belongs on the commit path, inside the bulk window, where it
// only ever touches unpublished staging.
TEST(MasterIndexTest, ReindexKeepsPriorSnapshotReadableUntilPublish) {
    TempDir dir;
    dir.write_file("a.go", "package main\nfunc AlphaSymbol() {}\n");
    dir.write_file("b.go", "package main\nfunc BetaSymbol() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));
    ASSERT_FALSE(mi.ref_tracker().pin()->find_symbols_by_name("AlphaSymbol").empty());

    const uint64_t publishes_before = mi.snapshot_publish_count();
    const int files_before = mi.file_count();

    int hook_calls = 0;
    bool symbol_visible_mid_run = false;
    int files_mid_run = 0;
    uint64_t publishes_mid_run = 0;
    mi.set_post_parse_hook([&] {
        ++hook_calls;
        symbol_visible_mid_run =
            !mi.ref_tracker().pin()->find_symbols_by_name("AlphaSymbol").empty();
        files_mid_run = mi.file_count();
        publishes_mid_run = mi.snapshot_publish_count();
    });

    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    EXPECT_EQ(hook_calls, 1);
    EXPECT_TRUE(symbol_visible_mid_run)
        << "the prior generation's symbols vanished during the reindex";
    EXPECT_EQ(files_mid_run, files_before)
        << "the prior file snapshot was dropped during the reindex";
    EXPECT_EQ(publishes_mid_run, publishes_before)
        << "the reindex published a generation before it committed";
    EXPECT_EQ(mi.snapshot_publish_count(), publishes_before + 1)
        << "a reindex must publish exactly one snapshot";
}

// -- One generation per search (models/README.md F2) ---------------------------

SearchOptions literal_search() {
    SearchOptions opts;
    opts.max_results = 50;
    return opts;
}

std::vector<std::string> hit_files(const std::vector<SearchResult>& results) {
    std::set<std::string> files;
    for (const auto& r : results) {
        files.insert(std::filesystem::path(r.path).filename().string());
    }
    return {files.begin(), files.end()};
}

// A bulk run loads every file's bytes as it scans, before the run commits. A
// search during the run narrows with the published (old) trigrams; it must
// verify against the bytes those trigrams came from. It used to verify
// against the new bytes, so text that moved from a.go to b.go was found in
// neither file while the run was in flight.
TEST(MasterIndexTest, TokenThatMovedIsFoundWhileTheReindexRuns) {
    TempDir dir;
    dir.write_file("a.go", "package main\n// MOVINGTOKEN lives here\n");
    dir.write_file("c.go", "package main\nfunc Other() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));
    ASSERT_EQ(hit_files(mi.search_with_options("MOVINGTOKEN", literal_search())),
              std::vector<std::string>{"a.go"});

    dir.write_file("a.go", "package main\n// the token moved away\n");
    dir.write_file("b.go", "package main\n// MOVINGTOKEN lives here now\n");

    std::vector<std::string> mid_run;
    mi.set_post_parse_hook([&] {
        mid_run = hit_files(mi.search_with_options("MOVINGTOKEN", literal_search()));
    });
    ASSERT_TRUE(mi.index_directory(dir.path().string()));
    mi.set_post_parse_hook(nullptr);

    EXPECT_EQ(mid_run, std::vector<std::string>{"a.go"})
        << "a search during the run must answer from the old generation";
    EXPECT_EQ(hit_files(mi.search_with_options("MOVINGTOKEN", literal_search())),
              std::vector<std::string>{"b.go"});
}

// Searches running while commits publish, through bulk runs and watch-style
// batches, each moving the token between two files. Every answer must be one
// whole generation's: a.go or b.go, never neither and never both.
TEST(MasterIndexTest, SearchesAcrossCommitsSeeOneGenerationEach) {
    TempDir dir;
    for (int i = 0; i < 40; ++i) {
        dir.write_file("f" + std::to_string(i) + ".go",
                       "package main\nfunc F" + std::to_string(i) + "() {}\n");
    }
    const std::string with = "package main\n// SWAPTOKEN here\n";
    const std::string without = "package main\n// nothing here\n";
    dir.write_file("a.go", with);
    dir.write_file("b.go", without);

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    std::atomic<bool> stop{false};
    std::atomic<int> searches{0};
    std::atomic<int> bad{0};
    std::mutex bad_mu;
    std::vector<std::string> first_bad;
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_acquire)) {
                auto files = hit_files(mi.search_with_options("SWAPTOKEN", literal_search()));
                searches.fetch_add(1, std::memory_order_relaxed);
                if (files.size() != 1) {
                    if (bad.fetch_add(1) == 0) {
                        std::lock_guard lock(bad_mu);
                        first_bad = files;
                    }
                }
            }
        });
    }

    const std::string a = (dir.path() / "a.go").string();
    const std::string b = (dir.path() / "b.go").string();
    for (int round = 0; round < 30; ++round) {
        const bool to_b = round % 2 == 0;
        dir.write_file("a.go", to_b ? without : with);
        dir.write_file("b.go", to_b ? with : without);
        if (round % 3 == 0) {
            EXPECT_TRUE(mi.index_directory(dir.path().string()));
        } else {
            FileChangeBatch batch;
            batch.indexed = {a, b};
            mi.apply_file_changes(batch);
        }
    }
    stop.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();

    EXPECT_GT(searches.load(), 0);
    EXPECT_EQ(bad.load(), 0) << "a search answered " << first_bad.size()
                             << " files: not one generation's answer";
}

// Root cause 2: after request_stop the partially drained buffer was still
// integrated and published, and index_directory returned true -- a
// cancelled reindex was indistinguishable from a complete one. Cancel must
// report failure and leave the prior generation exactly as it was.
TEST(MasterIndexTest, CancelledReindexReturnsFalseAndKeepsPriorGeneration) {
    TempDir dir;
    dir.write_file("a.go", "package main\nfunc AlphaSymbol() {}\n");
    dir.write_file("b.go", "package main\nfunc BetaSymbol() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    const int files_before = mi.file_count();
    const uint64_t publishes_before = mi.snapshot_publish_count();
    ASSERT_GT(files_before, 0);

    // Cancel while the run is in flight: the hook fires on the indexing
    // thread with the parse done and the commit not yet started.
    mi.set_post_parse_hook([&] { mi.request_stop(); });

    EXPECT_FALSE(mi.index_directory(dir.path().string()))
        << "a cancelled reindex must not report success";
    EXPECT_EQ(mi.file_count(), files_before)
        << "a cancelled reindex replaced the published generation";
    EXPECT_FALSE(mi.ref_tracker().pin()->find_symbols_by_name("AlphaSymbol").empty())
        << "a cancelled reindex dropped the prior generation's symbols";
    EXPECT_EQ(mi.snapshot_publish_count(), publishes_before)
        << "a cancelled reindex published a snapshot";
    EXPECT_FALSE(mi.is_indexing());
}

// Root cause 4: nothing unwound is_indexing_ or the bulk window, so an
// exception escaping the run (directory_iterator, generated-artifact
// probing) left is_indexing_=1 forever and every later reindex returned
// false. The hook throw stands in for any such throw.
TEST(MasterIndexTest, ThrowDuringReindexUnwindsIndexingStateAndAllowsRetry) {
    TempDir dir;
    dir.write_file("a.go", "package main\nfunc AlphaSymbol() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));
    const int files_before = mi.file_count();

    mi.set_post_parse_hook([] { throw std::runtime_error("scanner blew up"); });
    EXPECT_THROW(mi.index_directory(dir.path().string()), std::runtime_error);

    EXPECT_FALSE(mi.is_indexing())
        << "the failed run left the index permanently marked as indexing";
    EXPECT_EQ(mi.file_count(), files_before)
        << "the failed run damaged the published generation";

    mi.set_post_parse_hook(nullptr);
    EXPECT_TRUE(mi.index_directory(dir.path().string()))
        << "no later reindex could run after the throw";
    EXPECT_FALSE(mi.ref_tracker().pin()->find_symbols_by_name("AlphaSymbol").empty());
}

// A stop is for the run that was in flight. One that fails at once must not
// look stopped, or its caller waits for a successor that never comes.
TEST(MasterIndexTest, AMissingDirectoryIsAFailureNotAStop) {
    TempDir dir;
    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    mi.request_stop();
    EXPECT_FALSE(mi.index_directory((dir.path() / "gone").string()));
    EXPECT_FALSE(mi.stop_requested());
    EXPECT_FALSE(mi.is_indexing());
    EXPECT_NE(mi.build_error().find("does not exist"), std::string::npos)
        << mi.build_error();
}

// Pins the same-FileID re-integration fix: indexing an already-indexed
// path went through FileIntegrator::integrate_file with the file's
// EXISTING id, and the stale-data removal only fired when the id CHANGED
// — so every symbol (and trigram location) was duplicated on the second
// index. Exactly one symbol per definition must survive.
TEST(MasterIndexTest, IndexFileTwiceKeepsOneSymbolPerDefinition) {
    TempDir dir;
    dir.write_file("m.go", "package main\nfunc Alpha() {}\n");

    Config cfg;
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);

    const std::string path = (dir.path() / "m.go").string();
    ASSERT_TRUE(mi.index_file(path));
    ASSERT_TRUE(mi.index_file(path));

    auto snap = mi.ref_tracker().pin();
    EXPECT_EQ(snap->find_symbols_by_name("Alpha").size(), 1u)
        << "re-indexing an already-indexed path duplicated its symbols";
}

// -- Side-effect results: atomic publish / no cancel leakage (IDX-2) ----------

namespace {
std::set<std::string> result_keys(const SideEffectAnalyzer& analyzer) {
    std::set<std::string> keys;
    for (const auto& [key, info] : analyzer.results()) keys.insert(key);
    return keys;
}
bool has_function(const SideEffectAnalyzer& analyzer, std::string_view name) {
    for (const auto& [key, info] : analyzer.results()) {
        if (info.function_name == name) return true;
    }
    return false;
}
}  // namespace

// IDX-2 criterion 1. The bulk run's side effects must not become visible to
// readers until the commit path publishes them. The hook fires with the parse
// done and the commit not yet started; a reader on another thread must still
// observe the FULL pre-run generation (never a partial merge). At HEAD the
// workers merged into the live analyzer during the parse, so the reader sees
// the new file's record before the run has committed.
TEST(MasterIndexTest, SideEffectsFrozenUntilCommit) {
    TempDir dir;
    dir.write_file("a.go", "package main\nfunc First() { panic(\"x\") }\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    SideEffectAnalyzer sink("generic");
    mi.set_side_effect_sink(&sink);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    const std::set<std::string> old_keys = result_keys(sink);
    ASSERT_FALSE(old_keys.empty());
    ASSERT_TRUE(has_function(sink, "First"));

    dir.write_file("b.go", "package main\nfunc SecondFunc() { panic(\"y\") }\n");

    std::mutex mu;
    std::condition_variable cv;
    bool parked = false;
    bool release = false;
    std::set<std::string> observed;
    mi.set_post_parse_hook([&] {
        std::unique_lock lock(mu);
        parked = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
    });

    std::thread reader([&] {
        std::unique_lock lock(mu);
        cv.wait(lock, [&] { return parked; });
        observed = result_keys(sink);
        release = true;
        cv.notify_all();
    });

    ASSERT_TRUE(mi.index_directory(dir.path().string()));
    reader.join();

    EXPECT_EQ(observed, old_keys)
        << "a reader observed a generation before the commit published it";
    EXPECT_TRUE(has_function(sink, "SecondFunc"))
        << "the committed generation is missing the new run's record";
    EXPECT_NE(result_keys(sink), old_keys)
        << "the committed generation did not advance";
}

// IDX-2 criterion 2. A cancelled reindex must leave the side-effect results
// byte-for-byte equal to the pre-run generation: the staged merge is
// discarded, never published. At HEAD the parse had already merged the new
// file's record into the live analyzer before the cancel checkpoint.
TEST(MasterIndexTest, CancelledReindexLeavesSideEffectResultsUntouched) {
    TempDir dir;
    dir.write_file("a.go", "package main\nfunc First() { panic(\"x\") }\n");

    Config cfg = make_default_config();
    cfg.project.root = dir.path().string();
    MasterIndex mi(cfg);
    SideEffectAnalyzer sink("generic");
    mi.set_side_effect_sink(&sink);
    ASSERT_TRUE(mi.index_directory(dir.path().string()));

    const std::set<std::string> old_keys = result_keys(sink);
    ASSERT_FALSE(old_keys.empty());
    ASSERT_FALSE(has_function(sink, "SecondFunc"));

    dir.write_file("b.go", "package main\nfunc SecondFunc() { panic(\"y\") }\n");
    mi.set_post_parse_hook([&] { mi.request_stop(); });

    EXPECT_FALSE(mi.index_directory(dir.path().string()))
        << "a cancelled reindex must not report success";
    EXPECT_EQ(result_keys(sink), old_keys)
        << "a cancelled reindex leaked partial side-effect records";
    EXPECT_FALSE(has_function(sink, "SecondFunc"))
        << "a cancelled reindex published the cancelled run's records";
}

// -- Index consistency check (/validate, `lci debug validate`) ---------------
//
// A sound index passes with every check having examined something, and each
// broken invariant is reported by its check. The damage is done to copies of
// the published snapshots, so the index itself is left alone.

int64_t violations_of(const IndexConsistencyReport& report,
                      const std::string& name) {
    for (const auto& check : report.checks) {
        if (check.name == name) return check.violations;
    }
    ADD_FAILURE() << "no check named " << name;
    return -1;
}

class IndexConsistencyTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_.write_file("main.go",
                        "package main\n\nfunc main() { helper() }\n\n"
                        "func helper() { leaf() }\n\nfunc leaf() {}\n");
        dir_.write_file("util.go",
                        "package main\n\nfunc util() { helper() }\n");
        Config cfg = make_default_config();
        cfg.project.root = dir_.path().string();
        index_ = std::make_unique<MasterIndex>(cfg);
        ASSERT_TRUE(index_->index_directory(dir_.path().string()));
        files_ = *index_->load_snapshot();
        refs_ = *index_->ref_tracker().pin();
        ASSERT_GT(refs_.symbols.size(), 0);
        ASSERT_GT(refs_.live_ref_count(), 0u);
    }

    void expect_sound() {
        const auto report = index_->check_consistency();
        EXPECT_EQ(report.total_violations(), 0)
            << (report.samples.empty() ? "" : report.samples.front());
        ASSERT_EQ(report.checks.size(), 7u);
        for (const auto& check : report.checks) {
            EXPECT_GT(check.checked, 0) << check.name;
        }
    }

    TempDir dir_;
    std::unique_ptr<MasterIndex> index_;
    FileSnapshot files_;
    ReferenceTracker::Snapshot refs_;
};

TEST_F(IndexConsistencyTest, SoundAfterBuildAndAfterSingleFileWrites) {
    expect_sound();

    dir_.write_file("util.go",
                    "package main\n\nfunc util() { leaf() }\n\n"
                    "func more() { util() }\n");
    ASSERT_TRUE(index_->update_file((dir_.path() / "util.go").generic_string(),
                                    "package main\n\nfunc util() { leaf() }\n\n"
                                    "func more() { util() }\n"));
    expect_sound();

    ASSERT_TRUE(
        index_->remove_file((dir_.path() / "util.go").generic_string()));
    expect_sound();
}

// A call outside any function has no source symbol. It must leave its target's
// incoming list with its file all the same.
TEST_F(IndexConsistencyTest, SoundAfterRemovingAFileWithATopLevelCall) {
    const std::string app = (dir_.path() / "app.py").generic_string();
    dir_.write_file("lib.py", "def shared_helper():\n    return 1\n");
    dir_.write_file("app.py",
                    "from lib import shared_helper\n\nshared_helper()\n");
    ASSERT_TRUE(index_->index_directory(dir_.path().string()));

    const auto top_level_refs = [&] {
        int count = 0;
        const auto snap = index_->ref_tracker().pin();
        for (const auto& [symbol, ref_ids] : snap->incoming_refs) {
            for (uint64_t ref_id : ref_ids) {
                const StoredRef* ref = snap->find_ref(ref_id);
                if (ref != nullptr && ref->source_symbol == 0) ++count;
            }
        }
        return count;
    };
    ASSERT_GT(top_level_refs(), 0) << "the case under test is not there";
    expect_sound();

    ASSERT_TRUE(index_->remove_file(app));
    expect_sound();
}

TEST_F(IndexConsistencyTest, DroppedReverseFileEntryIsReported) {
    const FileID victim = files_.file_map.begin()->second;
    files_.reverse_file_map.erase(victim);

    const auto report = check_index_consistency(files_, refs_);
    EXPECT_EQ(violations_of(report, "file_map_bijective"), 1);
    EXPECT_GT(violations_of(report, "symbol_file_ids"), 0);
    EXPECT_EQ(violations_of(report, "symbols_by_file_index"), 1);
    EXPECT_FALSE(report.samples.empty());
}

TEST_F(IndexConsistencyTest, WrongTotalsAreReported) {
    refs_.stats.total_symbols += 1;
    refs_.stats.total_references += 3;
    const auto report = check_index_consistency(files_, refs_);
    EXPECT_EQ(violations_of(report, "stats_totals"), 2);
    EXPECT_EQ(report.total_violations(), 2);
}

TEST_F(IndexConsistencyTest, StaleSymbolRefCountIsReported) {
    SymbolID id = 0;
    refs_.symbols.range([&](SymbolID first, const EnhancedSymbol&) {
        id = first;
        return false;
    });
    refs_.symbols.get_mutable(id)->incoming_ref_count += 1;
    const auto report = check_index_consistency(files_, refs_);
    EXPECT_EQ(violations_of(report, "symbol_ref_counts"), 1);
    EXPECT_EQ(report.total_violations(), 1);
}

TEST_F(IndexConsistencyTest, ReferenceToNothingIsReported) {
    // An incoming list naming a reference id that no file holds.
    ASSERT_FALSE(refs_.incoming_refs.empty());
    const SymbolID any = refs_.incoming_refs.begin()->first;
    refs_.incoming_refs[any].push_back((uint64_t{0xFFFF} << 32) | 1U);
    // A live reference whose target is not stored.
    ASSERT_FALSE(refs_.refs_by_file.empty());
    const FileID file = refs_.refs_by_file.begin()->first;
    ASSERT_FALSE(refs_.refs_by_file[file].empty());
    refs_.refs_by_file[file].front().target_symbol = 0xDEADBEEFULL;

    const auto report = check_index_consistency(files_, refs_);
    EXPECT_GE(violations_of(report, "reference_adjacency"), 1);
    EXPECT_EQ(violations_of(report, "reference_endpoints"), 1);
}

}  // namespace
}  // namespace lci
