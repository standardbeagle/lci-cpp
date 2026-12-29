#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/core/project_dictionary.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/handlers_core.h>
#include <lci/mcp/handlers_explore.h>
#include <lci/search/element_search.h>
#include <lci/search/file_scope.h>
#include <lci/search/search_engine.h>

#include <nlohmann/json.hpp>

#include "unique_temp.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace lci {
namespace {

using nlohmann::json;

class ProjectDictionaryTest : public ::testing::Test {
  protected:
    void SetUp() override {
        root_ = test::unique_temp_dir("lci_project_dictionary_");
        std::filesystem::create_directories(root_ / "src");
        std::filesystem::create_directories(root_ / "tests");
        write("src/Worktrees.cs",
              "public class GitWorktrees\n"
              "{\n"
              "    /// <summary>The place on disk of one checkout.</summary>\n"
              "    public string FolderFor(string branch) { return branch; }\n"
              "\n"
              "    /// <summary>Throws a checkout away.</summary>\n"
              "    public void Drop(string branch) { }\n"
              "}\n");
        write("src/Orders.cs",
              "public class OrderBook\n"
              "{\n"
              "    public int CountOpen() { return 0; }\n"
              "    // the worktree folder is not used here\n"
              "    public int CountClosed() { return 1; }\n"
              "}\n");
        write("tests/test_worktrees.py",
              "def test_folder_for_worktree():\n"
              "    pass\n");
    }
    void TearDown() override {
        index_.reset();
        std::filesystem::remove_all(root_);
    }
    void write(const std::string& name, const std::string& text) {
        std::ofstream(root_ / name) << text;
    }
    void index() {
        Config config;
        config.project.root = root_.string();
        index_ = std::make_unique<MasterIndex>(config);
        index_->index_directory(root_.string());
    }
    std::string first(const std::string& question,
                      const SearchOptions& options = {}) {
        const json found =
            elements_for(*index_, question, options, {Level::Name}, 10);
        return found["elements"].empty()
                   ? ""
                   : found["elements"][0]["name"].get<std::string>();
    }
    json word(const std::string& asked) {
        const auto answer = mcp::handle_dict({{"word", asked}}, *index_);
        EXPECT_FALSE(answer.is_error) << answer.text;
        return json::parse(answer.text)["words"].at(0);
    }

    std::filesystem::path root_;
    std::unique_ptr<MasterIndex> index_;
};

TEST_F(ProjectDictionaryTest, WordsOfNameParentAndCommentFindTheElement) {
    index();
    EXPECT_EQ(first("worktree folder"), "FolderFor");
    // Neither word is in its name: one is in its comment, one in neither.
    EXPECT_EQ(first("place of a checkout"), "FolderFor");
    EXPECT_EQ(first("count of open orders"), "CountOpen");
}

TEST_F(ProjectDictionaryTest, SearchKeepsToFilesTypesAndNoTests) {
    index();
    SearchOptions in_tests;
    in_tests.path_scope = "tests";
    EXPECT_EQ(first("worktree folder", in_tests), "test_folder_for_worktree");
    SearchOptions classes;
    classes.symbol_types = {"class"};
    EXPECT_EQ(first("git worktree", classes), "GitWorktrees");
    SearchOptions no_tests = in_tests;
    no_tests.exclude_tests = true;
    EXPECT_EQ(first("worktree folder", no_tests), "");
    SearchOptions wrong;
    wrong.symbol_types = {"clas"};
    EXPECT_TRUE(elements_for(*index_, "worktree folder", wrong, {}, 10)
                    .contains("error"));
}

TEST_F(ProjectDictionaryTest, GlossaryComesBeforeEverythingElse) {
    write("GLOSSARY.md",
          "# Words\n\n"
          "**Worktree**: a second folder of the same repository.\n"
          "_Avoid_: clone, sandbox\n");
    index();
    const json clone = word("clone");
    EXPECT_EQ(clone["term"]["name"], "Worktree");
    EXPECT_EQ(clone["term"]["meaning"],
              "a second folder of the same repository.");
    EXPECT_EQ(clone["term"]["avoid"], (json{"clone", "sandbox"}));
    EXPECT_EQ(clone["term"]["file"], "GLOSSARY.md");
    EXPECT_FALSE(clone.contains("guesses"));
    EXPECT_EQ(first("sandbox folder"), "FolderFor");
}

TEST_F(ProjectDictionaryTest, PhraseToAvoidFindsWhatTheTermNames) {
    write("src/Paths.cs",
          "public class Paths { public string BranchArea() { return null; } }\n");
    index();
    EXPECT_NE(first("private zone"), "BranchArea");
    EXPECT_NE(first("open the private zone"), "BranchArea");

    write("GLOSSARY.md",
          "**Branch area**: where a branch is worked on.\n"
          "_Avoid_: private zone\n");
    index();
    EXPECT_EQ(first("private zone"), "BranchArea");
    EXPECT_EQ(first("open the private zone"), "BranchArea");
    // Half of the phrase is not the phrase.
    EXPECT_NE(first("private"), "BranchArea");
    EXPECT_EQ(first("branch area"), "BranchArea");
}

TEST_F(ProjectDictionaryTest, AGlossaryUnderDocsIsRead) {
    std::filesystem::create_directories(root_ / "docs");
    write("src/Paths.cs",
          "public class Paths { public string BranchArea() { return null; } }\n");
    write("docs/glossary.md",
          "# Glossary\n\n"
          "**Private zone**\n"
          "A place of its own for the work of one\n"
          "**branch** of the repository.\n"
          "- In the code: `branch-area` (`src/Paths.cs`), also in names such as "
          "BA.\n"
          "- Avoid: sandbox, own corner\n");
    index();
    ASSERT_EQ(index_->dictionary()->terms().size(), 1u);
    const json term = word("sandbox")["term"];
    EXPECT_EQ(term["name"], "Private zone");
    EXPECT_EQ(term["meaning"],
              "A place of its own for the work of one **branch** of the "
              "repository.");
    EXPECT_EQ(term["in_code"], json{"branch-area"});
    EXPECT_EQ(term["avoid"], (json{"sandbox", "own corner"}));
    EXPECT_EQ(term["file"], "docs/glossary.md");
    EXPECT_EQ(word("BranchArea")["term"]["name"], "Private zone");
    for (const char* question : {"private zone", "sandbox", "own corner"}) {
        EXPECT_EQ(first(question), "BranchArea") << question;
    }
}

TEST_F(ProjectDictionaryTest, TheRightNameComesBeforeAWordToAvoid) {
    write("src/Session.cs",
          "public class Session { public void SubscribeToOutput() { } }\n"
          "public class Web { public void ClientOutput() { } }\n");
    write("GLOSSARY.md",
          "**Session**: one run of a tool.\n_Avoid_: client, connection\n");
    index();
    EXPECT_EQ(first("session output"), "SubscribeToOutput");
    EXPECT_EQ(first("client output"), "ClientOutput");
}

TEST_F(ProjectDictionaryTest, ARightNameOfSeveralWordsComesFirstToo) {
    write("src/Session.cs",
          "public class SessionHost { public void SubscribeToOutput() { } }\n"
          "public class Web { public void RemoteSessionOutput() { } }\n");
    write("GLOSSARY.md",
          "**Detachable session**: goes on when nobody is attached.\n"
          "In the code: `session-host`\n"
          "_Avoid_: remote session\n");
    index();
    EXPECT_EQ(first("session host output"), "SubscribeToOutput");
    EXPECT_EQ(first("detachable session output"), "SubscribeToOutput");
}

TEST_F(ProjectDictionaryTest, ASentenceAboutTheCodeGivesNoNames) {
    write("GLOSSARY.md",
          "**Session**: one run of a tool.\n"
          "In the codebase, `Client` opens a session.\n");
    index();
    const json term = word("session")["term"];
    EXPECT_FALSE(term.contains("in_code"));
    EXPECT_EQ(term["meaning"],
              "one run of a tool. In the codebase, `Client` opens a session.");
}

TEST_F(ProjectDictionaryTest, AGlossaryHasOneOfItsUsualNames) {
    std::filesystem::create_directories(root_ / "docs");
    write("Glossary.md", "**Lease**: who may work on it.\n");
    write("docs/domain-dictionary.md", "**Epic**: tasks of one goal.\n");
    write("docs/Ubiquitous-Language.md", "**Slice**: a part of an epic.\n");
    write("docs/notes.md", "**Card**: not of the glossary.\n");
    index();
    EXPECT_EQ(word("lease")["term"]["file"], "Glossary.md");
    EXPECT_EQ(word("epic")["term"]["file"], "docs/domain-dictionary.md");
    EXPECT_EQ(word("slice")["term"]["file"], "docs/Ubiquitous-Language.md");
    EXPECT_FALSE(word("card").contains("term"));
}

TEST_F(ProjectDictionaryTest, DividersInAGlossaryAreNoTerms) {
    write("GLOSSARY.md",
          "**Worktree**: a second folder.\n\n###\n\n```sh\n########\n```\n"
          "### Lease\nWho may work on it.\n");
    index();
    EXPECT_EQ(word("lease")["term"]["name"], "Lease");
    EXPECT_EQ(index_->dictionary()->terms().size(), 2u);
}

TEST_F(ProjectDictionaryTest, AClearedIndexHasNoWords) {
    index();
    ASSERT_GT(index_->dictionary()->named_with("folder"), 0);
    ASSERT_TRUE(index_->clear());
    EXPECT_EQ(index_->dictionary()->named_with("folder"), 0);
}

#ifndef _WIN32
TEST_F(ProjectDictionaryTest, AGlossaryElsewhereIsNotRead) {
    const auto outside = test::unique_temp_dir("lci_glossary_outside_");
    std::filesystem::create_directories(outside);
    std::ofstream(outside / "notes.md") << "**Sandbox**: not of the project.\n";
    std::filesystem::create_symlink(outside / "notes.md",
                                    root_ / "GLOSSARY.md");
    index();
    EXPECT_TRUE(index_->dictionary()->terms().empty());
    std::filesystem::remove_all(outside);
}
#endif

TEST_F(ProjectDictionaryTest, PathOfDictIsReadInAnySpelling) {
    index();
    const auto found = [&](const std::string& path) {
        const auto answer = mcp::handle_dict(
            {{"word", "worktree folder"}, {"path", path}}, *index_);
        EXPECT_FALSE(answer.is_error) << answer.text;
        return json::parse(answer.text)["elements"].size();
    };
    const size_t in_src = found("src");
    ASSERT_GT(in_src, 0u);
    for (const std::string& same :
         {std::string("src/"), std::string("./src"), std::string("././src"),
          std::string(".//src"), std::string("src\\"),
          (root_ / "src").generic_string()}) {
        EXPECT_EQ(found(same), in_src) << same;
    }
    EXPECT_EQ(found("."), found(""));
    EXPECT_EQ(found(root_.generic_string()), found(""));

    // The same for the paths of the command line and /dict, and with a root
    // that ends in a slash.
    const auto in_paths = [&](std::vector<std::string> paths) {
        SearchOptions options;
        options.path_scopes = std::move(paths);
        return dictionary_answer(*index_, "worktree folder", options,
                                 kDefaultLevels, kElementsShown)["elements"]
            .size();
    };
    for (const std::string& same :
         {std::string("src/"), std::string("./src"), std::string("././src"),
          std::string(".//src"), std::string("src\\"),
          (root_ / "src").generic_string()}) {
        EXPECT_EQ(in_paths({same}), in_src) << same;
    }
    EXPECT_EQ(in_paths({"."}), found(""));
    EXPECT_EQ(in_paths({"src", "./"}), found(""));
    EXPECT_EQ(in_paths({"sr"}), 0u);
    SearchOptions whole;
    whole.path_scope = "/repo";
    EXPECT_TRUE(FileScope(whole, "/repo/").has("/repo/a.cs"));
    whole.path_scope = "/other";
    EXPECT_FALSE(FileScope(whole, "/repo/").has("/repo/a.cs"));
    EXPECT_GT(found("."), in_src);
    EXPECT_EQ(found("sr"), 0u);
}

TEST_F(ProjectDictionaryTest, WithoutTheGlossaryItsWordFindsNothingOfIt) {
    index();
    EXPECT_FALSE(word("sandbox").contains("term"));
    EXPECT_EQ(word("sandbox")["elements_named"], 0);
}

TEST_F(ProjectDictionaryTest, UsualSynonymsAreGuessesAndOnlyTheLastResort) {
    write("src/Auth.cs",
          "public class A { public void Authenticate() { } }\n");
    index();
    const auto dictionary = index_->dictionary();
    // A word that names here have needs no guess.
    EXPECT_FALSE(word("authenticate").contains("guesses"));
    const json login = word("login");
    EXPECT_EQ(login["elements_named"], 0);
    EXPECT_TRUE(login.contains("guesses")) << login;
}

TEST_F(ProjectDictionaryTest, WordsAreOfTheTypeAndNotOfTheParameters) {
    write("src/mux.go",
          "package mux\n\ntype Router struct{}\n\n"
          "func (r *Router) Register(path, handler string) {}\n");
    write("src/add.cpp", "int add(int first, int second) { return first; }\n");
    index();
    const auto dictionary = index_->dictionary();
    const auto words = [&](const std::string& name) {
        const auto found = index_->ref_tracker().pin()->find_symbols_by_name(name);
        return found.size() == 1 ? dictionary->tags_of(*found.front()).words
                                 : std::vector<std::string>{};
    };
    EXPECT_EQ(words("Register"),
              (std::vector<std::string>{"register", "router"}));
    EXPECT_EQ(words("add"), std::vector<std::string>{"add"});
    EXPECT_EQ(first("router register"), "Register");
}

TEST_F(ProjectDictionaryTest, McpSearchNamesElementsBeforeLines) {
    index();
    SearchEngine engine(*index_);
    const auto ask = [&](json params) {
        const auto answer = mcp::handle_search(params, *index_, &engine);
        EXPECT_FALSE(answer.is_error) << answer.text;
        return json::parse(answer.text);
    };
    const json found = ask({{"pattern", "worktree folder"}});
    ASSERT_TRUE(found.contains("elements"));
    EXPECT_EQ(found["elements"][0]["name"], "FolderFor");
    EXPECT_FALSE(found["results"].empty());

    const json in_src = ask({{"pattern", "worktree folder"}, {"path", "src"}});
    ASSERT_FALSE(in_src["results"].empty());
    for (const std::string& same :
         {std::string("./src/"), std::string("././src"), std::string(".//src"),
          std::string("src\\"), (root_ / "src").generic_string()}) {
        EXPECT_EQ(ask({{"pattern", "worktree folder"}, {"path", same}}), in_src)
            << same;
    }
    for (const char* all : {".", "./", "/"}) {
        EXPECT_EQ(ask({{"pattern", "worktree folder"}, {"path", all}}), found)
            << all;
    }

    // Elements without a line that holds the phrase are no empty answer.
    for (const char* output : {"line", "files", "count", "graph"}) {
        const json none = ask({{"pattern", "zebra unicorn"},
                               {"output", output}});
        EXPECT_TRUE(none.contains("hint")) << output;
    }
    const json no_lines = ask({{"pattern", "orders booked"}});
    ASSERT_EQ(no_lines["total_matches"], 0);
    ASSERT_TRUE(no_lines.contains("elements"));
    EXPECT_FALSE(no_lines.contains("hint")) << no_lines["hint"];

    // The command line asks the same function through /dict.
    EXPECT_EQ(found["elements"],
              dictionary_answer(*index_, "worktree folder", {}, kDefaultLevels,
                                kElementsShown)["elements"]);

    // With every level nothing is left to say the cost of.
    const json whole = ask({{"pattern", "worktree folder"},
                            {"levels", "all,body"}});
    EXPECT_TRUE(whole.contains("elements"));
    EXPECT_FALSE(whole.contains("costs"));

    // Exact, regular and other searches stay what they were.
    for (const json& exact :
         {json{{"pattern", "FolderFor"}},
          json{{"pattern", "worktree folder"}, {"semantic", false}},
          json{{"pattern", "worktree fol.er"}, {"flags", "rx"}},
          json{{"pattern", "worktree folder"}, {"flags", "cs"}},
          json{{"pattern", "return branch;"}}}) {
        EXPECT_FALSE(ask(exact).contains("elements")) << exact;
    }
}

TEST(IsQuestionTest, PlainWordsOnly) {
    for (const char* yes : {"worktree folder", "where is the lease renewed?",
                            "read a file, then parse it", "add-on list"}) {
        EXPECT_TRUE(is_question(yes)) << yes;
    }
    for (const char* no : {"", " ", "worktree", "FolderFor", "return x;",
                           "int main(", "a|b c", "foo.*bar baz", "a == b"}) {
        EXPECT_FALSE(is_question(no)) << no;
    }
}

}  // namespace
}  // namespace lci
