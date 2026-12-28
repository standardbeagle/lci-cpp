// `lci show` stands in for reading a file. These tests hold what it prints
// against the file: whole bodies, true line numbers, and whatever is left out
// named with a command that shows it.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <lci/config.h>
#include <lci/core/symbol_filter.h>
#include <lci/core/symbol_source.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/handlers_explore.h>

#include "unique_temp.h"

namespace lci {
namespace {

class ShowSourceTest : public ::testing::Test {
  protected:
    void SetUp() override {
        root_ = lci::test::unique_temp_dir("lci_show_");
        std::filesystem::create_directories(root_);
    }
    void TearDown() override {
        index_.reset();
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    void write(const std::string& path, const std::string& text) {
        std::filesystem::create_directories((root_ / path).parent_path());
        std::ofstream(root_ / path, std::ios::binary) << text;
    }

    void index() {
        config_.project.root = root_.string();
        index_ = std::make_unique<MasterIndex>(config_);
        index_->index_directory(root_.string());
    }

    std::string show(const std::string& target, int max_lines = kShowMaxLines) {
        ShownSource shown = show_source(*index_, {target}, max_lines);
        EXPECT_TRUE(shown.not_found.empty()) << shown.text;
        return shown.text;
    }

    /// Lines `first` to `last` of a text as show prints them.
    static std::string numbered(const std::string& text, int first, int last) {
        std::istringstream in(text);
        std::string line, out;
        for (int n = 1; std::getline(in, line); ++n) {
            if (n >= first && n <= last)
                out += std::to_string(n) + "\t" + line + "\n";
        }
        return out;
    }

    static bool has(const std::string& text, const std::string& part) {
        return text.find(part) != std::string::npos;
    }

    std::filesystem::path root_;
    Config config_;
    std::unique_ptr<MasterIndex> index_;
};

const std::string kMover =
    "namespace App;\n"                                   // 1
    "\n"                                                 // 2
    "public class Mover {\n"                             // 3
    "    private int count;\n"                           // 4
    "\n"                                                 // 5
    "    /// <summary>Moves one.</summary>\n"            // 6
    "    /// <remarks>Twice.</remarks>\n"                // 7
    "    [Obsolete]\n"                                   // 8
    "    public int Move(int by) {\n"                    // 9
    "        count += by;\n"                             // 10
    "        return count;\n"                            // 11
    "    }\n"                                            // 12
    "\n"                                                 // 13
    "    public int Stop() {\n"                          // 14
    "        return 0;\n"                                // 15
    "    }\n"                                            // 16
    "}\n";                                               // 17

TEST_F(ShowSourceTest, WholeBodyWithItsCommentAndAttributes) {
    write("src/Mover.cs", kMover);
    index();
    EXPECT_EQ(show("Move"), "src/Mover.cs:6-12 method Mover.Move\n" +
                                numbered(kMover, 6, 12));
}

TEST_F(ShowSourceTest, EveryWayToNameAFunctionGivesTheSameAnswer) {
    write("src/Mover.cs", kMover);
    index();
    const std::string plain = show("Move");
    for (const char* target :
         {"Mover.Move", "Mover::Move", "Mover.cs:Move", "src/Mover.cs:Move",
          "src\\Mover.cs:Move", "src/Mover.cs:Mover.Move", " Move "}) {
        EXPECT_EQ(show(target), plain) << target;
    }
}

TEST_F(ShowSourceTest, SeveralTargetsInOneAnswer) {
    write("src/Mover.cs", kMover);
    index();
    const std::string both = show("Move") + "\n" + show("Stop");
    EXPECT_EQ(show("Move,Stop"), both);
    EXPECT_EQ(show_source(*index_, {"Move", "Stop"}).text, both);
}

TEST_F(ShowSourceTest, ATypeInTheNameChoosesBetweenTheMethodsOfThatName) {
    write("a.go",
          "package a\n\ntype A struct{}\ntype B struct{}\n\n"
          "func (a *A) Run() int { return 1 }\n\n"
          "func (b *B) Run() int { return 2 }\n");
    index();
    EXPECT_TRUE(has(show("Run"), "return 1"));
    EXPECT_TRUE(has(show("Run"), "return 2"));
    EXPECT_FALSE(has(show("B.Run"), "return 1"));
    EXPECT_TRUE(has(show("B.Run"), "return 2"));
}

TEST_F(ShowSourceTest, RangeAnswersWithTheWholeFunctionsItTouches) {
    write("src/Mover.cs", kMover);
    index();
    EXPECT_EQ(show("src/Mover.cs:10-11"),
              "src/Mover.cs:6-12 method Mover.Move\n" + numbered(kMover, 6, 12));
    EXPECT_EQ(show("src/Mover.cs:11-15"),
              "src/Mover.cs:6-16 method Mover.Move, method Mover.Stop\n" +
                  numbered(kMover, 6, 16));
    EXPECT_EQ(show("src/Mover.cs:4"),
              "src/Mover.cs:4-4\n" + numbered(kMover, 4, 4));
}

TEST_F(ShowSourceTest, RangeInAFunctionThatIsTooLongStaysTheRange) {
    std::string src = "package a\n\nfunc Long() {\n";
    for (int i = 0; i < 300; ++i) src += "\tf(" + std::to_string(i) + ")\n";
    src += "}\n";
    write("long.go", src);
    index();
    const std::string text = show("long.go:100-110");
    EXPECT_TRUE(has(text, "long.go:100-110\n" + numbered(src, 100, 110)))
        << text;
    EXPECT_TRUE(has(text, "part of function Long, lines 3-304: lci show "
                          "'long.go:3-304' --max-lines 302"))
        << text;
}

TEST_F(ShowSourceTest, LongFunctionGivesHeadOutlineAndTheCommandForTheRest) {
    std::string src = "package a\n\nfunc Long(n int) {\n";
    for (int i = 0; i < 100; ++i) {
        src += "\tif n > " + std::to_string(i) + " {\n\t\twork()\n\t}\n";
    }
    src += "}\n";  // line 304
    write("long.go", src);
    index();
    const std::string text = show("Long");
    EXPECT_TRUE(has(text, "long.go:3-304 function Long\n" +
                              numbered(src, 3, 52) +
                              "... lines 53-304 not shown. In them:\n"))
        << text;
    EXPECT_TRUE(has(text, "55\tif n > 17 {\n")) << text;
    EXPECT_TRUE(has(text, " more\n")) << text;
    EXPECT_TRUE(has(text, "next: lci show 'long.go:53-252'; all: lci show "
                          "'long.go:3-304' --max-lines 302"))
        << text;
    // The commands it names do what they say.
    EXPECT_TRUE(has(show("long.go:53-252"), numbered(src, 53, 252)));
    EXPECT_EQ(show("long.go:3-304", 302),
              "long.go:3-304 function Long\n" + numbered(src, 3, 304));
    EXPECT_EQ(show("Long", 302),
              "long.go:3-304 function Long\n" + numbered(src, 3, 304));
}

TEST_F(ShowSourceTest, LongTypeOutlinesTheMembersThatAreNotShown) {
    std::string src = "class Big:\n";
    for (int i = 0; i < 80; ++i) {
        src += "    def m" + std::to_string(i) + "(self):\n        return " +
               std::to_string(i) + "\n\n";
    }
    write("big.py", src);
    index();
    const std::string text = show("Big");
    EXPECT_FALSE(has(text, "method Big.m5\n")) << text;
    EXPECT_TRUE(has(text, "  53-54 method Big.m17\n")) << text;
}

TEST_F(ShowSourceTest, MoreDefinitionsThanFitAreListedNotDropped) {
    for (int f = 0; f < 5; ++f) {
        std::string src = "package a\n\nfunc Same() {\n";
        for (int i = 0; i < 60; ++i) src += "\twork()\n";
        write("f" + std::to_string(f) + ".go", src + "}\n");
    }
    index();
    const std::string text = show("Same");
    EXPECT_TRUE(has(text, "f0.go:3-64 function Same\n3\t")) << text;
    EXPECT_TRUE(has(text, "f2.go:3-64 function Same\n3\t")) << text;
    EXPECT_TRUE(has(text, "2 more named Same, not shown")) << text;
    EXPECT_TRUE(has(text, "  f3.go:3-64 function Same\n")) << text;
    EXPECT_TRUE(has(text, "  f4.go:3-64 function Same\n")) << text;
}

TEST_F(ShowSourceTest, SaysWhyATargetNamedNothing) {
    write("src/Mover.cs", kMover);
    index();
    const auto missing = show_source(
        *index_, {"Move,Nope", "src/Mover.cs:Nope", "gone.cs:Move",
                  "src/Mover.cs:90-95", "src/Mover.cs"});
    EXPECT_EQ(missing.not_found,
              (std::vector<std::string>{"Nope", "src/Mover.cs:Nope",
                                        "gone.cs:Move", "src/Mover.cs:90-95",
                                        "src/Mover.cs"}));
    const std::string& text = missing.text;
    EXPECT_TRUE(has(text, "9\t    public int Move(int by) {")) << text;
    EXPECT_TRUE(has(text, "no symbol named Nope in the index")) << text;
    EXPECT_TRUE(has(text, "no symbol named Nope in src/Mover.cs")) << text;
    EXPECT_TRUE(has(text, "file not found: gone.cs")) << text;
    EXPECT_TRUE(has(text, "it has 17 lines")) << text;
    EXPECT_TRUE(has(text, "src/Mover.cs is a file")) << text;
}

TEST_F(ShowSourceTest, SaysThatTheFileHasChangedSinceItWasIndexed) {
    write("src/Mover.cs", kMover);
    index();
    EXPECT_FALSE(has(show("Move"), "has changed"));
    write("src/Mover.cs", "// one line more\n" + kMover);
    EXPECT_TRUE(has(show("Move"), "src/Mover.cs has changed since"));
}

TEST_F(ShowSourceTest, CommentBehindCodeAndBlankLineAreNotTheFunctions) {
    const std::string src =
        "int before; /* about before */\n"
        "int first() { return 1; }\n"
        "\n"
        "// about nothing\n"
        "\n"
        "/* about\n"
        "   second */\n"
        "template <class T>\n"
        "T second(T v) { return v; }\n";
    write("a.cpp", src);
    index();
    EXPECT_EQ(show("first"), "a.cpp:2-2 function first\n" + numbered(src, 2, 2));
    EXPECT_EQ(show("second"),
              "a.cpp:6-9 function second\n" + numbered(src, 6, 9));
}

TEST_F(ShowSourceTest, CommentThatOnlyEndsLikeABlockCommentTakesNoCodeAlong) {
    const std::string src =
        "/* about the file */\n"
        "int unrelated() { return 1; }\n"
        "// handles the closing */\n"
        "int line_comment() { return 2; }\n"
        "/* a */ int x = 0; /* b */\n"
        "int two_comments() { return 3; }\n"
        "/* c */ int y = 0; /* d\n"
        "   e */\n"
        "int code_before() { return 4; }\n";
    write("a.cpp", src);
    index();
    EXPECT_EQ(show("line_comment"),
              "a.cpp:3-4 function line_comment\n" + numbered(src, 3, 4));
    EXPECT_EQ(show("two_comments"),
              "a.cpp:6-6 function two_comments\n" + numbered(src, 6, 6));
    EXPECT_EQ(show("code_before"),
              "a.cpp:9-9 function code_before\n" + numbered(src, 9, 9));
}

TEST_F(ShowSourceTest, RangeOverTheLimitNamesOnlyWhatItPrints) {
    write("src/Mover.cs", kMover);
    index();
    const std::string text = show("src/Mover.cs:6-16", 8);
    EXPECT_TRUE(text.starts_with("src/Mover.cs:6-13 method Mover.Move\n" +
                                 numbered(kMover, 6, 13)))
        << text;
    EXPECT_TRUE(has(text, "lines 14-16 not shown")) << text;
    EXPECT_FALSE(has(text, "Mover.Stop")) << text;
}

TEST_F(ShowSourceTest, LargestLimitShowsTheWholeFunction) {
    write("src/Mover.cs", kMover);
    index();
    const int most = std::numeric_limits<int>::max();
    EXPECT_EQ(show("src/Mover.cs:10-12", most), show("Move"));
    EXPECT_EQ(show("Move", most), show("Move"));
}

TEST_F(ShowSourceTest, TargetWithoutAFileBeforeTheColonNamesNothing) {
    write("src/Mover.cs", kMover);
    write("src/closure.js", "run(() => {\n  return 1;\n});\n");
    index();
    for (const char* target :
         {":10-12", ":", ":Move", ".Move", "::Move", "src/Mover.cs:.Move",
          "src/Mover.cs:", "src/closure.js:"}) {
        const ShownSource shown = show_source(*index_, {target});
        EXPECT_EQ(shown.not_found, std::vector<std::string>{target})
            << shown.text;
    }
}

TEST_F(ShowSourceTest, FileWhoseContentTheIndexLetGoIsReadFromDisk) {
    write("src/Mover.cs", kMover);
    index();
    const std::string before = show("Move");
    const auto chosen = find_indexed_file(*index_, "src/Mover.cs", false);
    ASSERT_TRUE(chosen);
    index_->file_content_store().invalidate_file_by_id(chosen->id);
    EXPECT_EQ(show("Move"), before);
    EXPECT_EQ(show("src/Mover.cs:10-11"), before);

    write("src/Mover.cs", std::string(10, '\n') + kMover);
    EXPECT_TRUE(has(show("src/Mover.cs:10-11"), "has changed since"));

    std::filesystem::remove(root_ / "src/Mover.cs");
    const ShownSource gone = show_source(*index_, {"Move"});
    EXPECT_EQ(gone.not_found, std::vector<std::string>{"Move"});
    EXPECT_TRUE(has(gone.text, "cannot be read now")) << gone.text;
}

TEST_F(ShowSourceTest, McpToolAnswersWithTheSameText) {
    write("src/Mover.cs", kMover);
    index();
    const auto ok = mcp::handle_show({{"targets", "Move,Nope"}}, *index_);
    EXPECT_FALSE(ok.is_error);
    EXPECT_EQ(ok.text, show_source(*index_, {"Move,Nope"}).text);
    EXPECT_TRUE(mcp::handle_show({{"targets", "Nope"}}, *index_).is_error);
    EXPECT_TRUE(mcp::handle_show(nlohmann::json::object(), *index_).is_error);
    for (const char* nothing : {"Nope,", ",Nope", "Nope,,Missing", " ", ","}) {
        EXPECT_TRUE(mcp::handle_show({{"targets", nothing}}, *index_).is_error)
            << nothing;
    }
}

}  // namespace
}  // namespace lci
