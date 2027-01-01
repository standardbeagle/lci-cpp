// Code at a commit: `at` on /show, /browse-file and /search, and /changed.
// Real git, a real server. The answer must be that of the commit, whatever
// the files on the disk say.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <xxhash.h>

#include <lci/config.h>
#include <lci/core/line_endings.h>
#include <lci/core/subprocess.h>
#include <lci/git/provider.h>
#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>
#include <lci/server/client.h>
#include <lci/server/server.h>

#include "../src/server/commit_indexes.h"
#include "lci_binary.h"
#include "test_socket.h"
#include "unique_temp.h"

namespace lci {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

class CommitIndexTest : public ::testing::Test {
  protected:
    void SetUp() override {
        repo_ = test::unique_temp_dir("lci_commit_");
        fs::create_directories(repo_);
        git({"init", "-q", "-b", "trunk"});
        write("app/move.go",
              "package app\n\nfunc Move() int {\n\treturn old_way()\n}\n\n"
              "func Stop() {\n}\n");
        write("app/gone.go", "package app\n\nfunc Gone() {\n\tMove()\n}\n");
        write("app/same.go", "package app\n\nfunc Same() {\n\tMove()\n}\n");
        write("other/far.go", "package other\n\nfunc Far() {\n}\n");
        write("app/.gitignore", "left_out.go\n");
        write("app/left_out.go", "package app\n\nfunc LeftOut() {\n}\n");
        git({"add", "-f", "."});
        commit("first");
        git({"tag", "one"});

        write("app/move.go",
              "package app\n\nfunc Stop() {\n}\n\n"
              "func Move() int {\n\tx := 1\n\treturn new_way(x)\n}\n");
        fs::remove(repo_ / "app/gone.go");
        write("app/new.go", "package app\n\nfunc New() {\n\tMove()\n}\n");
        git({"add", "-A", "."});
        commit("second");
        git({"tag", "two"});

        // Not committed.
        write("app/move.go",
              "package app\n\nfunc Move() int {\n\treturn not_yet_in()\n}\n");
    }

    void TearDown() override {
        client_.reset();
        if (server_ && server_->is_running()) server_->shutdown();
        std::error_code ec;
        fs::remove(address_, ec);
        fs::remove_all(repo_, ec);
    }

    void write(const std::string& path, const std::string& text) const {
        fs::create_directories((repo_ / path).parent_path());
        std::ofstream(repo_ / path, std::ios::binary) << text;
    }
    void git(std::vector<std::string> args) const {
        args.insert(args.begin(), "git");
        std::string out;
        ASSERT_TRUE(subprocess::run_capture(args, repo_.string(), out))
            << args[1];
    }
    void commit(const std::string& subject) const {
        git({"-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c",
             "commit.gpgsign=false", "commit", "-q", "-m", subject});
    }

    /// Indexes `directory` of the repository and serves it.
    void serve(const std::string& directory) {
        config_.project.root = (repo_ / directory).string();
        index_ = std::make_unique<MasterIndex>(config_);
        ASSERT_TRUE(index_->index_directory(config_.project.root))
            << index_->build_error();
        engine_ = std::make_unique<SearchEngine>(*index_);
        server_ = std::make_unique<IndexServer>(config_, *index_, engine_.get());
        address_ = test::next_test_server_address();
        server_->set_socket_path(address_);
        ASSERT_TRUE(server_->start());
        client_ = std::make_unique<Client>(address_);
    }

    std::string show(const std::string& target, const std::string& at) {
        std::string error;
        const auto shown = client_->show({target}, 200, at, error);
        return shown ? shown->at("text").get<std::string>() : error;
    }
    std::vector<std::string> outline(const std::string& file,
                                     const std::string& at) {
        BrowseFileRequest request;
        request.file = file;
        request.at = at;
        std::string error;
        const auto found = client_->browse_file(request, error);
        if (!found) return {error};
        std::vector<std::string> names;
        for (const auto& s : found->at("symbols")) names.push_back(s.at("name"));
        return names;
    }
    size_t hits(const std::string& text, const std::string& at) {
        std::string error;
        const auto found =
            client_->search(text, 100, false, false, error, {}, at);
        EXPECT_TRUE(found) << error;
        return found ? found->at("results").size() : 0;
    }
    json changed(const std::string& range) {
        std::string error;
        const auto found = client_->changed(range, error);
        return found ? *found : json(error);
    }

    fs::path repo_;
    Config config_;
    std::unique_ptr<MasterIndex> index_;
    std::unique_ptr<SearchEngine> engine_;
    std::unique_ptr<IndexServer> server_;
    std::unique_ptr<Client> client_;
    std::string address_;
};

constexpr auto npos = std::string::npos;

TEST_F(CommitIndexTest, ShowsTheCodeOfTheCommit) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    EXPECT_NE(show("Move", "one").find("old_way"), npos);
    EXPECT_NE(show("Move", "two").find("new_way"), npos);
    EXPECT_NE(show("Move", "HEAD~1").find("old_way"), npos);
    EXPECT_NE(show("Move", "").find("not_yet_in"), npos);
    EXPECT_NE(show("move.go:3-4", "one").find("old_way"), npos);
    EXPECT_NE(show("Gone", "one").find("func Gone"), npos);
    EXPECT_NE(show("Gone", "two").find("no symbol named Gone"), npos);
    // The disk has other text there, which is no reason for a warning.
    EXPECT_EQ(show("Move", "one").find("has changed since"), npos);
}

TEST_F(CommitIndexTest, CommandsInTheAnswerNameTheCommit) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    EXPECT_NE(show("nothing_here", "one").find("lci search --at 'one'"), npos);
    EXPECT_NE(show("gone.go:Nope", "one").find("lci browse --at 'one'"), npos);
    const std::string missing = show("new.go:New", "one");
    EXPECT_NE(missing.find("no file new.go in one"), npos) << missing;
}

TEST_F(CommitIndexTest, OutlineAndSearchReadTheCommit) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    EXPECT_EQ(outline("move.go", "one"),
              (std::vector<std::string>{"Move", "Stop"}));
    EXPECT_EQ(outline("move.go", "two"),
              (std::vector<std::string>{"Stop", "Move"}));
    EXPECT_EQ(outline("move.go", ""), (std::vector<std::string>{"Move"}));
    EXPECT_EQ(hits("old_way", "one"), 1U);
    EXPECT_EQ(hits("old_way", "two"), 0U);
    EXPECT_EQ(hits("not_yet_in", "two"), 0U);
    EXPECT_EQ(hits("not_yet_in", ""), 1U);
}

TEST_F(CommitIndexTest, TheContentThatAnOutlineMustBeOfIsThatOfTheCommit) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    const auto browse = [&](const std::string& text) {
        BrowseFileRequest request;
        request.file = "move.go";
        request.at = "one";
        char hash[17];
        std::snprintf(hash, sizeof(hash), "%016llx",
                      static_cast<unsigned long long>(
                          XXH64(text.data(), text.size(), 0)));
        request.if_content_hash = hash;
        std::string error;
        return client_->browse_file(request, error).has_value();
    };
    EXPECT_TRUE(browse(
        "package app\n\nfunc Move() int {\n\treturn old_way()\n}\n\n"
        "func Stop() {\n}\n"));
    EXPECT_FALSE(browse(
        "package app\n\nfunc Move() int {\n\treturn not_yet_in()\n}\n"));
}

TEST_F(CommitIndexTest, HoldsTheFilesTheIndexWouldHold) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    // Another directory of the repository, and one that is ignored.
    EXPECT_NE(show("Far", "one").find("no symbol named"), npos);
    EXPECT_NE(show("LeftOut", "one").find("no symbol named"), npos);
}

TEST_F(CommitIndexTest, ARefThatIsNoCommitIsAnError) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    EXPECT_NE(show("Move", "no_such_ref").find("git knows no commit"), npos);
    EXPECT_NE(show("Move", "--output=x").find("git knows no commit"), npos);
    EXPECT_FALSE(fs::exists(repo_ / "x^{commit}"));
    EXPECT_FALSE(fs::exists(repo_ / "x"));
}

TEST_F(CommitIndexTest, AnEmptyRefDoesNotReadTheDisk) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    httplib::Client raw = test::make_test_http_client(address_);
    for (const auto& [path, body] : std::vector<std::pair<const char*, json>>{
             {"/show", {{"targets", {"Move"}}, {"at", ""}}},
             {"/search", {{"pattern", "Move"}, {"at", ""}}},
             {"/browse-file", {{"file", "move.go"}, {"at", ""}}}}) {
        const auto answer = raw.Post(path, body.dump(), "application/json");
        ASSERT_TRUE(answer) << path;
        EXPECT_EQ(answer->status, 400) << path << answer->body;
    }
    std::string out;
    const std::string lci = test::lci_binary_path().string();
    for (const char* verb : {"show", "browse", "search"}) {
        EXPECT_FALSE(subprocess::run_capture(
            {lci, verb, "Move", "--at", "", "-r", repo_.string()}, "", out))
            << verb;
        EXPECT_EQ(out.find("not_yet_in"), npos) << out;
    }
}

TEST(CommitClientTest, AnAnswerThatNamesNoCommitIsAnError) {
    // As a server answers that does not know `at`.
    httplib::Server old;
    old.Post("/show", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(R"({"text": "of the disk", "not_found": []})",
                        "application/json");
    });
    const std::string address = test::next_test_server_address();
#ifdef _WIN32
    ASSERT_TRUE(old.bind_to_port(
        "127.0.0.1", std::stoi(address.substr(address.rfind(':') + 1))));
#else
    old.set_address_family(AF_UNIX);
    ASSERT_TRUE(old.bind_to_port(address, 80));
#endif
    std::thread serving([&] { old.listen_after_bind(); });
    old.wait_until_ready();
    Client client(address);
    std::string error;
    EXPECT_TRUE(client.show({"Move"}, 200, "", error)) << error;
    EXPECT_FALSE(client.show({"Move"}, 200, "main", error));
    EXPECT_NE(error.find("older build"), npos) << error;
    old.stop();
    serving.join();
    std::error_code ec;
    fs::remove(address, ec);
}

TEST_F(CommitIndexTest, AMovedBranchIsReadAnew) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    EXPECT_NE(show("Move", "trunk").find("new_way"), npos);
    git({"add", "-A", "."});
    commit("third");
    EXPECT_NE(show("Move", "trunk").find("not_yet_in"), npos);
}

TEST_F(CommitIndexTest, ListsTheChangedFunctions) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    const json expected = json::array(
        {{{"change", "removed"},
          {"file", "gone.go"},
          {"name", "Gone"},
          {"line", 3},
          {"lines_before", 3}},
         {{"change", "changed"},
          {"file", "move.go"},
          {"name", "Move"},
          {"line", 6},
          {"lines_before", 3},
          {"lines_after", 4}},
         {{"change", "added"},
          {"file", "new.go"},
          {"name", "New"},
          {"line", 3},
          {"lines_after", 3}}});
    // Stop only moved.
    EXPECT_EQ(changed("one..two").value("functions", json()), expected);
    EXPECT_EQ(changed("one...two").value("functions", json()), expected);
    EXPECT_EQ(changed("two..two").value("functions", json()), json::array());

    // Without a head: the files as they are, edits included.
    const json now = changed("two").value("functions", json());
    ASSERT_EQ(now.size(), 2U) << now;
    EXPECT_EQ(now[0].at("name"), "Move");
    EXPECT_EQ(now[0].at("lines_after"), 3);
    EXPECT_EQ(now[1].at("name"), "Stop");
    EXPECT_EQ(now[1].at("change"), "removed");
}

TEST_F(CommitIndexTest, NamesAFileThatChangedOutsideOfFunctions) {
    write("app/same.go", "package app\n\n// new\nfunc Same() {\n\tMove()\n}\n");
    git({"checkout", "-q", "app/move.go"});
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    const json found = changed("two");
    EXPECT_EQ(found.value("functions", json()), json::array());
    EXPECT_EQ(found.value("other_files", json()), json::array({"same.go"}));
}

TEST_F(CommitIndexTest, OutsideARepositoryIsAnError) {
    fs::remove_all(repo_ / ".git");
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    EXPECT_NE(show("Move", "one").find("in no git repository"), npos);
}


TEST_F(CommitIndexTest, ARangeWithoutAHeadGoesToTheLastCommit) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    // Not to the files on the disk, where Move is another one.
    EXPECT_EQ(changed("one.."), changed("one..two"));
    EXPECT_EQ(changed("one..."), changed("one..two"));
    EXPECT_NE(changed("one"), changed("one..two"));
}

TEST_F(CommitIndexTest, OtherLineEndsAreNoChange) {
    write("app/move.go",
          "package app\r\n\r\nfunc Stop() {\r\n}\r\n\r\n"
          "func Move() int {\r\n\tx := 1\r\n\treturn new_way(x)\r\n}\r\n");
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    json found = changed("two");
    EXPECT_EQ(found.value("functions", json()), json::array()) << found;
    EXPECT_EQ(found.value("other_files", json()), json::array()) << found;

    const std::string edited =
        "package app\r\n\r\nfunc Stop() {\r\n}\r\n\r\n"
        "func Move() int {\r\n\treturn 7\r\n}\r\n";
    write("app/move.go", edited);
    ASSERT_TRUE(
        index_->update_file((repo_ / "app/move.go").string(), edited));
    found = changed("two");
    ASSERT_EQ(found.at("functions").size(), 1U) << found;
    EXPECT_EQ(found["functions"][0].at("name"), "Move");
    EXPECT_EQ(found.value("other_files", json()), json::array()) << found;
}

TEST(LineEndings, CountAsTheSameOnlyAtTheEndOfALine) {
    EXPECT_TRUE(same_lines("a\r\nb\n", "a\nb\r\n"));
    EXPECT_TRUE(same_lines("", ""));
    EXPECT_FALSE(same_lines("a\rb", "ab"));
    EXPECT_FALSE(same_lines("a\r", "a"));
    EXPECT_FALSE(same_lines("a\n", "a"));
    EXPECT_FALSE(same_lines("a\r\n", "a"));
    EXPECT_FALSE(same_lines("a\r\r\n", "a\n"));
    EXPECT_FALSE(same_lines("a\r\nb", "a\nc"));
}

TEST_F(CommitIndexTest, AFileThatAlsoChangedOutsideOfFunctionsIsNamed) {
    write("app/move.go",
          "package app\n\nimport \"fmt\"\n\nfunc Stop() {\n}\n\n"
          "func Move() int {\n\treturn 7\n}\n");
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    const json found = changed("two");
    ASSERT_EQ(found.at("functions").size(), 1U) << found;
    EXPECT_EQ(found.value("other_files", json()), json::array({"move.go"}));
}

TEST_F(CommitIndexTest, AFileWithUnknownFunctionsIsNotCompared) {
    config_.index.max_parse_file_size = 1000;
    write("app/lib.js", "function a() { return 1; }\nfunction b() {}\n");
    git({"add", "app/lib.js"});
    commit("lib");
    git({"tag", "lib"});
    write("app/lib.js", "function a() { return 2; }\n// " +
                            std::string(1000, 'x') + "\n");
    git({"checkout", "-q", "app/move.go"});
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    const json found = changed("lib");
    EXPECT_EQ(found.value("functions", json()), json::array())
        << found["functions"].size();
    ASSERT_EQ(found.at("not_compared").size(), 1U);
    EXPECT_EQ(found["not_compared"][0].at("file"), "lib.js");
    EXPECT_EQ(found["not_compared"][0].at("reason"), "oversize");
}

TEST_F(CommitIndexTest, FilesOfASubmoduleAreNotAdded) {
    const std::string sub = (repo_ / "app/sub").string();
    write("app/sub/in.go", "package sub\n\nfunc In() {\n}\n");
    std::string out;
    ASSERT_TRUE(subprocess::run_capture({"git", "init", "-q", sub}, "", out));
    ASSERT_TRUE(subprocess::run_capture({"git", "-C", sub, "add", "."}, "", out));
    ASSERT_TRUE(subprocess::run_capture(
        {"git", "-C", sub, "-c", "user.name=t", "-c",
         "user.email=t@example.invalid", "-c", "commit.gpgsign=false", "commit",
         "-q", "-m", "in"},
        "", out));
    git({"checkout", "-q", "app/move.go"});
    git({"-c", "advice.addEmbeddedRepo=false", "add", "app/sub"});
    commit("with a submodule");
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    const json found = changed("HEAD");
    EXPECT_EQ(found.value("functions", json()), json::array());
    EXPECT_EQ(found.value("not_compared", json()),
              json::array({{{"file", "sub"}, {"reason", "submodule"}}}));
    // Nor when the commit is from before the submodule.
    for (const auto& f : changed("two").value("functions", json())) {
        EXPECT_NE(f.at("file"), "sub/in.go") << f;
    }
}

TEST_F(CommitIndexTest, FilesBehindASymbolicLinkAreNotAdded) {
    git({"checkout", "-q", "app/move.go"});
    std::error_code ec;
    fs::create_symlink("same.go", repo_ / "app/link.go", ec);
    if (ec) GTEST_SKIP() << "no symbolic links here: " << ec.message();
    write("app/real/deep.go", "package real\n\nfunc Deep() {\n}\n");
    git({"add", "-A", "app"});
    commit("with a link");
    config_.index.follow_symlinks = true;
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    ASSERT_TRUE(index_->load_snapshot()->file_map.contains(
        (repo_ / "app/link.go").generic_string()));
    const json found = changed("HEAD");
    EXPECT_EQ(found.value("functions", json()), json::array());
    EXPECT_EQ(found.value("not_compared", json()),
              json::array({{{"file", "link.go"}, {"reason", "symlink"}}}));
}

/// The time between a save and the watcher's update of the index, held open:
/// this server has no watcher.
class CommitIndexBehindTheDiskTest : public CommitIndexTest {
  protected:
    void SetUp() override {
        CommitIndexTest::SetUp();
        git({"checkout", "-q", "app/move.go"});
        config_.index.watch_mode = false;
        ASSERT_NO_FATAL_FAILURE(serve("app"));
    }
    void commit_all() const {
        git({"add", "-A", "."});
        commit("after the index was made");
    }
    static json not_up_to_date(const std::vector<std::string>& files) {
        json rows = json::array();
        for (const auto& file : files) {
            rows.push_back({{"file", file}, {"reason", "not_up_to_date"}});
        }
        return rows;
    }
    /// The answer names these files, and claims nothing of any other.
    void expect_only_behind(const json& found,
                            const std::vector<std::string>& files) const {
        EXPECT_EQ(found.value("not_compared", json()), not_up_to_date(files))
            << found;
        EXPECT_EQ(found.value("functions", json()), json::array()) << found;
        EXPECT_EQ(found.value("other_files", json()), json::array()) << found;
    }
};

TEST_F(CommitIndexBehindTheDiskTest, AnEditedFileIsNamed) {
    const std::string text = "package app\n\nfunc Same() {\n\tStop()\n}\n";
    write("app/same.go", text);
    commit_all();
    expect_only_behind(changed("HEAD~1"), {"same.go"});
    // A range with a head reads no file of the disk.
    const json between = changed("HEAD~1..HEAD");
    ASSERT_EQ(between.at("functions").size(), 1U) << between;
    EXPECT_EQ(between["functions"][0].at("name"), "Same");
    EXPECT_EQ(between.value("not_compared", json()), json::array());

    ASSERT_TRUE(index_->update_file((repo_ / "app/same.go").string(), text));
    const json found = changed("HEAD~1");
    ASSERT_EQ(found.at("functions").size(), 1U) << found;
    EXPECT_EQ(found["functions"][0].at("name"), "Same");
    EXPECT_EQ(found.value("not_compared", json()), json::array());
}

TEST_F(CommitIndexBehindTheDiskTest, AnAddedFileIsNamed) {
    write("app/deep/added.go", "package deep\n\nfunc Added() {\n}\n");
    // The index leaves these out also when it is up to date.
    write("app/left_out.go", "package app\n\nfunc Other() {\n}\n");
    write("app/empty.go", "");
    write("app/data.go", std::string("\x7f""ELF\0\0\0\0", 8));
    commit_all();
    expect_only_behind(changed("HEAD~1"), {"deep/added.go"});
}

TEST_F(CommitIndexBehindTheDiskTest, ADeletedFileIsNamed) {
    fs::remove(repo_ / "app/same.go");
    commit_all();
    expect_only_behind(changed("HEAD~1"), {"same.go"});
}

TEST_F(CommitIndexBehindTheDiskTest, AFileThatIsNowIgnoredIsNamed) {
    write("app/.gitignore", "left_out.go\nsame.go\n");
    commit_all();
    // The index of the commit is made by the new rules, without the file.
    expect_only_behind(changed("HEAD~1"), {".gitignore", "same.go"});
}

TEST_F(CommitIndexBehindTheDiskTest, AFileThatCannotBeReadIsNamedAsThat) {
    write("app/locked.go", "package app\n\nfunc Locked() {\n}\n");
    fs::permissions(repo_ / "app/locked.go", fs::perms::none);
    if (std::ifstream(repo_ / "app/locked.go")) {
        GTEST_SKIP() << "this user reads every file";
    }
    EXPECT_EQ(changed("HEAD").value("not_compared", json()),
              json::array({{{"file", "locked.go"}, {"reason", "unreadable"}}}));
}

TEST_F(CommitIndexBehindTheDiskTest, AFileThatIsBackAtTheCommitIsNamed) {
    ASSERT_TRUE(index_->update_file(
        (repo_ / "app/same.go").string(),
        "package app\n\nfunc Same() {\n\tStop()\n}\n"));
    expect_only_behind(changed("HEAD"), {"same.go"});
}

TEST_F(CommitIndexBehindTheDiskTest, OtherLineEndsAreUpToDate) {
    write("app/same.go", "package app\r\n\r\nfunc Same() {\r\n\tMove()\r\n}\r\n");
    expect_only_behind(changed("HEAD"), {});
}

TEST_F(CommitIndexTest, FunctionsWithOneNameAreEachComparedOnce) {
    // Both are Part.go(int a), until the first one takes a long.
    const auto text = [](const std::string& first, const std::string& last) {
        return "class One {\n  class Part {\n    int go(" + first +
               " a) {\n      return 1" + last +
               ";\n    }\n  }\n}\n"
               "class Two {\n  class Part {\n    int go(int a) {\n"
               "      return 2" + last + ";\n    }\n  }\n}\n";
    };
    write("app/Two.java", text("int", ""));
    git({"add", "app/Two.java"});
    commit("two parts");
    git({"tag", "both"});
    write("app/Two.java", text("long", " + 1"));
    git({"checkout", "-q", "app/move.go"});
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    const json found = changed("both").value("functions", json());
    ASSERT_EQ(found.size(), 2U) << found;
    EXPECT_EQ(found[0].at("change"), "changed") << found;
    EXPECT_EQ(found[1].at("change"), "changed") << found;
}

TEST_F(CommitIndexTest, AnOverloadIsComparedWithItself) {
    write("app/Over.java",
          "class Over {\n  int go(int a) {\n    return a;\n  }\n"
          "  int go(String s) {\n    return 1;\n  }\n}\n");
    git({"add", "app/Over.java"});
    commit("overloads");
    git({"tag", "over"});
    write("app/Over.java",
          "class Over {\n  int go(long l, long m) {\n    int x = 1;\n"
          "    int y = 2;\n    return x + y;\n  }\n"
          "  int go(int a) {\n    return a + 1;\n  }\n"
          "  int go(String s) {\n    return 2;\n  }\n}\n");
    git({"checkout", "-q", "app/move.go"});
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    const json found = changed("over").value("functions", json());
    ASSERT_EQ(found.size(), 3U) << found;
    EXPECT_EQ(found[0].at("change"), "added") << found;
    EXPECT_EQ(found[0].at("lines_after"), 5) << found;
    EXPECT_EQ(found[1].at("change"), "changed") << found;
    EXPECT_EQ(found[2].at("change"), "changed") << found;
}

TEST_F(CommitIndexTest, TheBudgetOfTheIndexHoldsForACommit) {
    // move.go, new.go, same.go and .gitignore.
    config_.index.max_file_count = 4;
    config_.index.overflow_policy = "reject";
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    EXPECT_NE(show("Move", "two").find("new_way"), npos);
    write("app/more.go", "package app\n\nfunc More() {\n}\n");
    git({"add", "app/more.go"});
    commit("one too many");
    EXPECT_NE(show("More", "HEAD").find("exceeds the indexing budget"), npos);
}

TEST_F(CommitIndexTest, APartialCloneThatLacksFilesIsAnError) {
    git({"config", "uploadpack.allowFilter", "true"});
    const fs::path whole = repo_;
    const fs::path part = test::unique_temp_dir("lci_partial_");
    std::string out;
    std::string url = whole.generic_string();
    url = (url.starts_with('/') ? "file://" : "file:///") + url;
    ASSERT_TRUE(subprocess::run_capture(
        {"git", "clone", "-q", "--filter=blob:none", url, part.string()}, "",
        out));
    repo_ = part;
    git({"config", "protocol.file.allow", "always"});
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    EXPECT_NE(show("Move", "one").find("partial clone"), npos);
    EXPECT_NE(show("Move", "two").find("new_way"), npos);

    // A commit that came later: naming it must not make git download it.
    repo_ = whole;
    git({"config", "uploadpack.allowAnySHA1InWant", "true"});
    write("app/new.go", "package app\n\nfunc Later() {\n}\n");
    git({"add", "-A", "."});
    commit("third");
    ASSERT_TRUE(subprocess::run_capture({"git", "rev-parse", "HEAD"},
                                        whole.string(), out));
    const std::string later = out.substr(0, out.find('\n'));
    repo_ = part;
    const std::vector<std::string> objects{
        "git", "-c", "protocol.allow=never", "cat-file",
        "--batch-all-objects", "--batch-check=%(objectname)"};
    std::string before;
    ASSERT_TRUE(subprocess::run_capture(objects, part.string(), before));
    EXPECT_NE(show("Later", later).find("git knows no commit"), npos);
    EXPECT_NE(changed("two..." + later).dump().find("no common ancestor"),
              npos);
    ASSERT_TRUE(subprocess::run_capture(objects, part.string(), out));
    EXPECT_EQ(out, before);

    // The analysis of changes still gets what it lacks, as git does.
    git({"config", "--unset", "protocol.file.allow"});
    git::Provider provider;
    ASSERT_TRUE(git::Provider::create(part.string(), provider));
    ASSERT_TRUE(provider.get_file_content("one", "app/move.go", out));
    EXPECT_NE(out.find("old_way"), npos);
    std::error_code ec;
    fs::remove_all(whole, ec);
}

TEST_F(CommitIndexTest, AServerThatStopsDoesNotFinishACommitFirst) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    std::promise<void> making;
    std::promise<void> go_on;
    server_->commits().set_making_hook([&] {
        making.set_value();
        go_on.get_future().wait_for(std::chrono::seconds(20));
    });
    auto shown = std::async(std::launch::async, [&] { return show("Move", "one"); });
    making.get_future().wait();
    auto stopped = std::async(std::launch::async, [&] { server_->shutdown(); });
    while (server_->is_running()) std::this_thread::yield();
    go_on.set_value();
    EXPECT_NE(shown.get().find("shutting down"), npos);
    stopped.get();
}

TEST_F(CommitIndexTest, ACommitThatIsStoppedAsksGitForNothingMore) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    CommitIndexes commits(*index_);
    commits.set_making_hook([&] {
        commits.close();
        fs::remove_all(repo_ / ".git");  // git would fail from here on
    });
    std::string error;
    EXPECT_EQ(commits.at("one", error), nullptr);
    EXPECT_NE(error.find("shutting down"), npos) << error;
}

TEST_F(CommitIndexTest, AServerThatIsToldToStopLetsNobodyWaitForACommit) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    std::promise<void> making;
    std::promise<void> go_on;
    server_->commits().set_making_hook([&] {
        making.set_value();
        go_on.get_future().wait_for(std::chrono::seconds(20));
    });
    auto one = std::async(std::launch::async, [&] { return show("Move", "one"); });
    making.get_future().wait();
    auto two = std::async(std::launch::async, [&] { return show("Move", "two"); });
    EXPECT_EQ(two.wait_for(std::chrono::milliseconds(300)),
              std::future_status::timeout);
    std::string error;
    Client(address_).shutdown(false, error);
    // While the first one is still being made.
    EXPECT_EQ(two.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    go_on.set_value();
    EXPECT_NE(two.get().find("shutting down"), npos);
    one.get();
}

TEST_F(CommitIndexTest, OneCommitIsMadeAtATimeAndKeptOnesDoNotWait) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    CommitIndexes commits(*index_);
    std::string error;
    const auto one = commits.at("one", error);
    ASSERT_TRUE(one) << error;

    std::atomic<int> made{0};
    std::promise<void> making;
    std::promise<void> go_on;
    commits.set_making_hook([&] {
        if (made++ == 0) making.set_value();
        go_on.get_future().wait_for(std::chrono::seconds(20));
    });
    const auto ask = [&commits](const std::string& ref) {
        return std::async(std::launch::async, [&commits, ref] {
            std::string why;
            const auto found = commits.at(ref, why);
            return found ? found->commit : why;
        });
    };
    auto first = ask("two");
    making.get_future().wait();
    EXPECT_EQ(commits.at("one", error), one);  // while the other is made
    auto second = ask("two");
    EXPECT_EQ(second.wait_for(std::chrono::milliseconds(200)),
              std::future_status::timeout);
    go_on.set_value();
    EXPECT_EQ(first.get(), second.get());
    EXPECT_EQ(made, 1);

    commits.set_making_hook({});
    commits.forget();
    EXPECT_NE(commits.at("one", error), one);
    commits.close();
    EXPECT_FALSE(commits.at("one", error));
    EXPECT_NE(error.find("shutting down"), npos);
    commits.open();
    EXPECT_TRUE(commits.at("one", error));
}

TEST_F(CommitIndexTest, ClosingEndsTheOneBeingMadeAndThoseThatWait) {
    ASSERT_NO_FATAL_FAILURE(serve("app"));
    CommitIndexes commits(*index_);
    std::promise<void> making;
    std::promise<void> go_on;
    commits.set_making_hook([&] {
        making.set_value();
        go_on.get_future().wait_for(std::chrono::seconds(20));
    });
    const auto ask = [&] {
        return std::async(std::launch::async, [&] {
            std::string why;
            return commits.at("one", why) ? std::string("made") : why;
        });
    };
    auto first = ask();
    making.get_future().wait();
    std::vector<std::future<std::string>> waiting;
    for (int i = 0; i < 9; ++i) waiting.push_back(ask());
    // Eight may wait; the ninth is refused at once.
    int refused = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (refused == 0 && std::chrono::steady_clock::now() < until) {
        for (auto& w : waiting) {
            refused += w.wait_for(std::chrono::milliseconds(5)) ==
                       std::future_status::ready;
        }
    }
    EXPECT_EQ(refused, 1);
    commits.close();
    int ended = 0;
    int busy = 0;
    for (auto& w : waiting) {
        const std::string why = w.get();  // before the first one is done
        ended += why.find("shutting down") != npos;
        busy += why.find("busy") != npos;
    }
    EXPECT_EQ(ended, 8);
    EXPECT_EQ(busy, 1);
    go_on.set_value();
    EXPECT_NE(first.get().find("shutting down"), npos);
}

}  // namespace
}  // namespace lci
