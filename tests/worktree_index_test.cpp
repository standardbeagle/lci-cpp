// The index of a second worktree starts from that of the first. It must hold
// what its own files say, to the byte, and give the answers of an index that
// was built from them alone.

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <lci/config.h>
#include <lci/core/symbol_source.h>
#include <lci/indexing/master_index.h>

#include "unique_temp.h"

namespace lci {
namespace {

namespace fs = std::filesystem;

class WorktreeIndexTest : public ::testing::Test {
  protected:
    void SetUp() override {
        root_ = lci::test::unique_temp_dir("lci_worktrees_");
        for (int i = 0; i < 30; ++i) {
            const std::string n = std::to_string(i);
            write("main", "pkg/f" + n + ".go",
                  "package pkg\n\nfunc F" + n + "() int {\n\treturn helper" +
                      std::to_string(i % 3) + "()\n}\n");
        }
        for (int i = 0; i < 3; ++i) {
            const std::string n = std::to_string(i);
            write("main", "pkg/h" + n + ".go",
                  "package pkg\n\nfunc helper" + n + "() int {\n\treturn " + n +
                      "\n}\n");
        }
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    fs::path tree(const std::string& name) const { return root_ / name; }

    void write(const std::string& name, const std::string& path,
               const std::string& text) const {
        fs::create_directories((tree(name) / path).parent_path());
        std::ofstream(tree(name) / path, std::ios::binary) << text;
    }

    void add_worktree(const std::string& name) const {
        fs::copy(tree("main"), tree(name), fs::copy_options::recursive);
    }

    std::unique_ptr<MasterIndex> index(
        const std::string& name, MasterIndex* sibling = nullptr,
        const std::function<void(Config&)>& change = {}) const {
        Config config;
        config.project.root = tree(name).string();
        if (change) change(config);
        auto out = std::make_unique<MasterIndex>(config);
        EXPECT_TRUE(out->index_directory(config.project.root, sibling))
            << out->build_error();
        return out;
    }

    /// The bytes of a file that both indexes hold at the same address.
    static bool shares_file(const MasterIndex& a, const MasterIndex& b,
                            const fs::path& in_a, const fs::path& in_b) {
        const auto of_a =
            a.file_content_store().get_file(a.path_to_id(in_a.generic_string()));
        const auto of_b =
            b.file_content_store().get_file(b.path_to_id(in_b.generic_string()));
        return of_a && of_a == of_b;
    }

    /// Everything an index says about its files, without ids and roots.
    std::map<std::string, std::string> all_of(const MasterIndex& index) const {
        std::map<std::string, std::string> out;
        const auto files = index.load_snapshot();
        const auto symbols = index.ref_tracker().pin();
        const fs::path root(index.config().project.root);
        auto place = [&](const EnhancedSymbol& s) {
            return fs::path(index.get_file_path(s.symbol.file_id))
                       .lexically_relative(root)
                       .generic_string() +
                   ":" + std::to_string(s.symbol.line) + " " + s.symbol.name;
        };
        for (const auto& [path, id] : files->file_map) {
            const std::string name =
                fs::path(path).lexically_relative(root).generic_string();
            std::string& says = out[name];
            says = std::string(index.file_content_store().get_content(id));
            std::set<std::string> lines;
            for (const auto& s : symbols->get_file_enhanced_symbols(id)) {
                std::string line = place(*s) + " in";
                for (const auto& scope : s->scope_chain) line += " " + scope.name;
                line += " refs " + std::to_string(s->incoming_ref_count) + "/" +
                        std::to_string(s->outgoing_ref_count);
                line += " <-";
                std::set<std::string> callers;
                for (SymbolID caller :
                     index.ref_tracker().get_caller_symbols(s->id)) {
                    callers.insert(place(*symbols->symbols.get(caller)));
                }
                for (const auto& c : callers) line += " " + c;
                lines.insert(line);
            }
            for (const auto& line : lines) says += "\n" + line;
        }
        return out;
    }

    /// Lines with the text, as path:line under the root.
    static std::set<std::string> found(const MasterIndex& index,
                                       const std::string& text) {
        std::set<std::string> out;
        for (const auto& hit : index.search(text, 0)) {
            out.insert(fs::path(hit.path)
                           .lexically_relative(index.config().project.root)
                           .generic_string() +
                       ":" + std::to_string(hit.line));
        }
        return out;
    }

    void expect_like_built_alone(const std::string& name,
                                 const MasterIndex& got) const {
        const auto alone = index(name);
        const auto says = all_of(got);
        const auto wants = all_of(*alone);
        EXPECT_EQ(says.size(), wants.size());
        for (const auto& [file, text] : wants) {
            const auto it = says.find(file);
            EXPECT_EQ(it == says.end() ? "(not there)" : it->second, text)
                << file;
        }
        for (const char* text : {"helper1", "return", "only_here", "F7", "pkg"}) {
            EXPECT_EQ(found(got, text), found(*alone, text)) << text;
        }
    }

    fs::path root_;
};

TEST_F(WorktreeIndexTest, SameFilesShareEverything) {
    const auto first = index("main");
    add_worktree("b");
    const auto second = index("b", first.get());
    EXPECT_TRUE(shares_file(*first, *second, tree("main") / "pkg/f7.go",
                            tree("b") / "pkg/f7.go"));
    EXPECT_EQ(second->path_to_id((tree("main") / "pkg/f7.go").generic_string()),
              FileID{0});
    expect_like_built_alone("b", *second);
}

TEST_F(WorktreeIndexTest, ChangedAddedAndRemovedFilesAreItsOwn) {
    const auto first = index("main");
    const auto before = all_of(*first);
    add_worktree("b");
    write("b", "pkg/h1.go",
          "package pkg\n\n// only_here\n\nfunc helper1() int {\n\treturn F7()\n}\n");
    write("b", "pkg/new.go",
          "package pkg\n\nfunc New() int {\n\treturn helper1()\n}\n");
    fs::remove(tree("b") / "pkg/f4.go");
    const auto second = index("b", first.get());

    EXPECT_TRUE(shares_file(*first, *second, tree("main") / "pkg/f7.go",
                            tree("b") / "pkg/f7.go"));
    EXPECT_FALSE(shares_file(*first, *second, tree("main") / "pkg/h1.go",
                             tree("b") / "pkg/h1.go"));
    expect_like_built_alone("b", *second);
    EXPECT_EQ(all_of(*first), before);
    EXPECT_TRUE(show_source(*second, {"helper1"}).text.find("return F7()") !=
                std::string::npos);
    EXPECT_TRUE(show_source(*first, {"helper1"}).text.find("return 1") !=
                std::string::npos);
}

TEST_F(WorktreeIndexTest, LaterWritesStayInTheirOwnWorktree) {
    auto first = index("main");
    add_worktree("b");
    auto second = index("b", first.get());
    const auto first_before = all_of(*first);

    write("b", "pkg/h2.go",
          "package pkg\n\n// only_here\nfunc helper2() int {\n\treturn 7\n}\n");
    FileChangeBatch changes;
    changes.indexed.push_back((tree("b") / "pkg/h2.go").generic_string());
    EXPECT_EQ(second->apply_file_changes(changes), 1u);
    expect_like_built_alone("b", *second);
    EXPECT_EQ(all_of(*first), first_before);

    // And the other way round, also once the first is gone.
    const auto second_before = all_of(*second);
    write("main", "pkg/h0.go", "package pkg\n\nfunc helper0() int { return 9 }\n");
    changes.indexed = {(tree("main") / "pkg/h0.go").generic_string()};
    EXPECT_EQ(first->apply_file_changes(changes), 1u);
    expect_like_built_alone("main", *first);
    first.reset();
    EXPECT_EQ(all_of(*second), second_before);
    EXPECT_TRUE(second->index_directory(tree("b").string()));
    EXPECT_EQ(all_of(*second), second_before);
}

TEST_F(WorktreeIndexTest, ContentsThatAreNotOnTheDiskGiveTheSameIndex) {
    const auto live = index("main");
    const auto before = all_of(*live);
    add_worktree("b");
    write("b", "pkg/h1.go",
          "package pkg\n\n// only_here\n\nfunc helper1() int {\n\treturn F7()\n}\n");
    write("b", "pkg/new.go",
          "package pkg\n\nfunc New() int {\n\treturn helper1()\n}\n");
    fs::remove(tree("b") / "pkg/f4.go");
    Config config;
    config.project.root = tree("main").string();
    MasterIndex got(config);
    std::string error;
    ScanResult listed;
    for (const auto& file : fs::recursive_directory_iterator(tree("b"))) {
        if (!file.is_regular_file()) continue;
        FileTask task;
        task.path = file.path().lexically_relative(tree("b")).generic_string();
        task.size = static_cast<int64_t>(file.file_size());
        listed.tasks.push_back(std::move(task));
    }
    ASSERT_TRUE(got.index_contents(
        *live, listed,
        [&](const auto& admitted, const auto& take) {
            for (const auto& task : admitted) {
                std::ifstream in(tree("b") / task.path, std::ios::binary);
                const std::string text{std::istreambuf_iterator<char>(in), {}};
                if (!take(task.path, text)) return false;
            }
            return true;
        },
        error))
        << error;
    expect_like_built_alone("b", got);
    EXPECT_EQ(all_of(*live), before);
}

TEST_F(WorktreeIndexTest, BuildsFromScratchWhenThereIsLittleToShare) {
    const auto first = index("main");
    add_worktree("b");
    for (int i = 0; i < 20; ++i) {
        write("b", "pkg/f" + std::to_string(i) + ".go",
              "package pkg\n\nfunc G" + std::to_string(i) + "() {}\n");
    }
    const auto second = index("b", first.get());
    expect_like_built_alone("b", *second);
    EXPECT_TRUE(found(*second, "F1()").empty());
}

TEST_F(WorktreeIndexTest, OtherIndexRulesShareNothing) {
    const auto first = index("main");
    add_worktree("b");
    const auto second = index("b", first.get(), [](Config& config) {
        config.exclude.push_back("**/h1.go");
    });
    EXPECT_FALSE(shares_file(*first, *second, tree("main") / "pkg/f7.go",
                             tree("b") / "pkg/f7.go"));
    EXPECT_EQ(second->file_count(), 32);
}

TEST_F(WorktreeIndexTest, AFileThatOnlyOneWorktreeIgnoresIsLeftOutThere) {
    const auto first = index("main");
    add_worktree("b");
    write("b", ".gitignore", "h1.go\n");
    const auto second = index("b", first.get());
    EXPECT_EQ(second->path_to_id((tree("b") / "pkg/h1.go").generic_string()),
              FileID{0});
    expect_like_built_alone("b", *second);
}

TEST_F(WorktreeIndexTest, AnEmptySiblingIsNoHelp) {
    Config config;
    config.project.root = tree("main").string();
    MasterIndex empty(config);
    add_worktree("b");
    const auto second = index("b", &empty);
    expect_like_built_alone("b", *second);
}

TEST_F(WorktreeIndexTest, UnreadableFileIsNotTheSiblings) {
    const auto main = index("main");
    add_worktree("linked");
    const fs::path file = tree("linked") / "pkg/f7.go";
    fs::permissions(file, fs::perms::none);
    if (std::ifstream(file).good()) {
        GTEST_SKIP() << "this user can read every file";
    }
    const auto linked = index("linked", main.get());
    EXPECT_EQ(linked->path_to_id(file.generic_string()), FileID{0});
    EXPECT_TRUE(found(*linked, "F7").empty());
    expect_like_built_alone("linked", *linked);
    fs::permissions(file, fs::perms::owner_all);
}

// In Go a directory names its package, and the root's directory is another in
// each worktree.
TEST_F(WorktreeIndexTest, NameOfTheSiblingsDirectoryBindsNothing) {
    write("main", "root.go", "package main\n\nfunc Make() int {\n\treturn 1\n}\n");
    write("main", "other/make.go",
          "package other\n\nfunc Make() int {\n\treturn 2\n}\n");
    write("main", "use/use.go",
          "package use\n\nfunc Use() int {\n\treturn main.Make()\n}\n");
    const auto main = index("main");
    add_worktree("linked");
    expect_like_built_alone("linked", *index("linked", main.get()));
}

TEST_F(WorktreeIndexTest, SiblingThatIsBeingBuiltIsNotWaitedFor) {
    const auto main = index("main");
    add_worktree("linked");
    std::promise<void> inside;
    std::promise<void> go_on;
    main->set_post_parse_hook([&] {
        inside.set_value();
        go_on.get_future().wait_for(std::chrono::seconds(20));
    });
    std::thread rebuild([&] { main->index_directory(tree("main").string()); });
    inside.get_future().wait();
    const auto begun = std::chrono::steady_clock::now();
    const auto linked = index("linked", main.get());
    EXPECT_LT(std::chrono::steady_clock::now() - begun,
              std::chrono::seconds(15));
    go_on.set_value();
    rebuild.join();
    expect_like_built_alone("linked", *linked);
}

}  // namespace
}  // namespace lci
