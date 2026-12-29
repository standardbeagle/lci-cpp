#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/git/name_check.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/handlers_explore.h>

#include <nlohmann/json.hpp>

#include "unique_temp.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace lci {
namespace git {
namespace {

using nlohmann::json;

class NameCheckTest : public ::testing::Test {
  protected:
    void SetUp() override {
        root_ = test::unique_temp_dir("lci_name_check_");
        write("src/Worktrees.cs",
              "public class GitWorktrees\n"
              "{\n"
              "    /// <summary>The place on disk of a branch.</summary>\n"
              "    public string FolderFor(string branch) { return branch; }\n"
              "    public void Drop(string branch) { }\n"
              "}\n");
        write("GLOSSARY.md",
              "**Worktree**: a second folder of the same repository.\n"
              "_Avoid_: checkout, working copy\n");
    }
    void TearDown() override {
        index_.reset();
        std::filesystem::remove_all(root_);
    }
    void write(const std::string& name, const std::string& text) {
        std::filesystem::create_directories((root_ / name).parent_path());
        std::ofstream(root_ / name) << text;
    }
    void index() {
        Config config;
        config.project.root = root_.string();
        index_ = std::make_unique<MasterIndex>(config);
        index_->index_directory(root_.string());
    }
    std::vector<NamingFinding> words(const std::string& name,
                                     const std::string& type = "",
                                     const std::string& file = "") {
        return NameCheck(*index_).of_words(named(name, type, file));
    }
    static SymbolInfo named(const std::string& name, const std::string& type,
                            const std::string& file, int line = 0) {
        SymbolInfo out;
        out.name = name;
        out.type = type;
        out.file_path = file;
        out.line = line;
        return out;
    }

    std::filesystem::path root_;
    std::unique_ptr<MasterIndex> index_;
};

TEST_F(NameCheckTest, AWordToAvoidNamesTheTermAndAnExample) {
    index();
    for (const char* name : {"CheckoutFolder", "WorkingCopyFolder"}) {
        const auto found = words(name);
        ASSERT_EQ(found.size(), 1u) << name;
        EXPECT_EQ(found[0].issue_type, NamingIssueType::SynonymSplit);
        EXPECT_NE(found[0].suggestion.find("Worktree"), std::string::npos);
        ASSERT_EQ(found[0].similar_names.size(), 1u);
        EXPECT_EQ(found[0].similar_names[0].name, "GitWorktrees");
        EXPECT_EQ(found[0].similar_names[0].file_path, "src/Worktrees.cs");
    }
    EXPECT_TRUE(words("WorktreeOwner").empty());
    EXPECT_TRUE(words("WorkingHours").empty());
}

TEST_F(NameCheckTest, TwoWordsForOneConceptAreMixed) {
    index();
    const auto found = words("WorktreeCheckout");
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].issue_type, NamingIssueType::MixedTerms);
}

TEST_F(NameCheckTest, ANameInTheCodeIsNoWordToAvoid) {
    write("docs/glossary.md",
          "**Detachable session**\n"
          "A session that goes on when nobody is attached.\n"
          "- In the code: `session-host`.\n"
          "- Avoid: session host, remote session\n");
    index();
    EXPECT_TRUE(words("SessionHostOwner").empty());
    const auto found = words("RemoteSessionOwner");
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].issue_type, NamingIssueType::SynonymSplit);
}

TEST_F(NameCheckTest, TheSameWordsInAnotherOrderAreFound) {
    index();
    const auto found = words("ForFolder", "method", "src/Other.cs");
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].issue_type, NamingIssueType::SameWords);
    EXPECT_EQ(found[0].similar_names.at(0).name, "FolderFor");
    // The same name in another case, and the element itself, say nothing.
    EXPECT_TRUE(words("folder_for", "method", "src/other.py").empty());
    EXPECT_TRUE(words("FolderFor", "method", "src/Worktrees.cs").empty());
}

TEST_F(NameCheckTest, HabitOfTheProjectSpeaksWhereNoGlossaryDoes) {
    std::string text = "package main\n";
    for (const char* name : {"User", "Order", "Page", "Lease", "Branch"}) {
        text += std::string("func Delete") + name + "() {}\n";
    }
    write("src/main.go", text);
    index();
    const auto found = words("RemoveNote", "function", "src/main.go");
    ASSERT_EQ(found.size(), 1u);
    EXPECT_NE(found[0].issue.find("'delete'"), std::string::npos)
        << found[0].issue;
    EXPECT_TRUE(words("DeleteNote", "function", "src/main.go").empty());
}

TEST_F(NameCheckTest, CaseOfATestFollowsTheProjectsTests) {
    const auto of_case = [&](const char* name, const char* file) {
        return NameCheck(*index_).of_case(named(name, "method", file));
    };
    write("tests/WorktreesTests.cs",
          "public class WorktreesTests\n{\n"
          "    public void FolderFor_EmptyBranch_Throws() { }\n"
          "    public void Drop_Twice_IsFine() { }\n}\n");
    index();
    EXPECT_FALSE(of_case("Drop_Unknown_Throws", "tests/WorktreesTests.cs"));
    EXPECT_FALSE(of_case("Drop_Unknown_Throws", "tests\\Helper.cs"));
    EXPECT_TRUE(of_case("Drop_Unknown_Throws", "src/Worktrees.cs"));

    write("tests/WorktreesTests.cs",
          "public class WorktreesTests\n{\n"
          "    public void FolderForEmptyBranch() { }\n"
          "    public void DropTwice() { }\n}\n");
    index();
    EXPECT_TRUE(of_case("Drop_Unknown_Throws", "tests/WorktreesTests.cs"));

    // A test file without functions says nothing about their names.
    write("tests/WorktreesTests.cs", "public class WorktreesTests { }\n");
    index();
    EXPECT_TRUE(of_case("Drop_Unknown_Throws", "tests/WorktreesTests.cs"));
}

TEST_F(NameCheckTest, ALocalIsNoElementToCount) {
    std::string text;
    for (const char* name : {"Order", "Lease", "Branch", "Worker", "Line",
                             "Place"}) {
        text += std::string("void delete") + name + "() {}\n";
    }
    write("src/items.cpp",
          text + "int run() {\n    int removeItem = 0;\n"
                 "    return removeItem;\n}\n");
    index();
    const auto found = NameCheck(*index_).of_words(
        named("removeItem", "variable", "src/items.cpp", 8));
    ASSERT_EQ(found.size(), 1u);
    EXPECT_NE(found[0].issue.find(", 0 other 'remove'"), std::string::npos)
        << found[0].issue;
}

TEST_F(NameCheckTest, ACommentThatSaysNothingIsNoFinding) {
    write("src/later.go",
          "package main\n// Not this.\nfunc Handle() {}\n");
    index();
    EXPECT_FALSE(NameCheck(*index_).of_search(
        named("Handle", "function", "src/later.go", 3)));
}

TEST_F(NameCheckTest, SaysWhatASearchForItsDescriptionShows) {
    std::string text = "package main\n";
    for (const char* name : {"RenewLease", "LeaseRenewal", "RenewedLease"}) {
        text += std::string("// ") + name + " renews the lease of a branch.\n" +
                "func " + name + "() {}\n";
    }
    text += "// Renews the lease of a branch.\nfunc Handle() {}\n";
    write("src/lease.go", text);
    write("tests/lease.go", text);
    index();
    NameCheck check(*index_);
    for (const char* test : {"tests/lease.go", "tests\\lease.go"}) {
        EXPECT_FALSE(check.of_search(named("Handle", "function", test, 9)))
            << test;
    }
    for (const std::string& file :
         {std::string("src/lease.go"), std::string("./src/lease.go"),
          std::string("././src/lease.go"), std::string(".//src/lease.go"),
          std::string("src\\lease.go"),
          (root_ / "src/lease.go").generic_string()}) {
        const auto found =
            check.of_search(named("Handle", "function", file, 9));
        ASSERT_TRUE(found) << file;
        EXPECT_EQ(found->issue_type, NamingIssueType::HardToFind);
        EXPECT_EQ(found->similar_names.size(), 3u);
    }
    EXPECT_FALSE(check.of_search(
        named("FolderFor", "method", "src/Worktrees.cs", 4)));
}

TEST_F(NameCheckTest, McpAnswersForANameOrAWordButNotBoth) {
    index();
    const auto answer = [&](const json& params) {
        const auto result = mcp::handle_dict(params, *index_);
        return std::pair(result.is_error, json::parse(result.text));
    };
    const auto [failed, body] = answer({{"name", "CheckoutFolder"}});
    EXPECT_FALSE(failed);
    ASSERT_EQ(body["findings"].size(), 1u);
    EXPECT_EQ(body["findings"][0]["issue_type"], "synonym_split");
    EXPECT_FALSE(body["elements"].empty());
    EXPECT_TRUE(answer(json::object()).first);
    EXPECT_TRUE(answer({{"name", "a"}, {"word", "b"}}).first);
}

}  // namespace
}  // namespace git
}  // namespace lci
